/* dpl_menu.c - the port's options menu (dpl_menu.h): the game's performance knobs, the port's switches and the
 * game's own developer table, on the game thread at the frame boundary.
 *
 * Opening it: SELECT + CIRCLE (Xita's settings chord), or a tap in the front screen's top-left corner (the game
 * reads only the panel's bottom half, as L3 / R3). SELECT alone is held back from the game for 120 ms so the chord
 * doesn't reach it as Back. While the menu is open the game waits in xd3d_r_present and the renderer shows its
 * last frame under the menu at the display's rate; afterwards the game gets a neutral pad until every button is
 * let go. Settings live in ux0:data/DPLVita/options.txt (key=value lines; tweak.N=V for the developer table).
 *
 * The developer table: 68 records at 0x3E50D0, 0x20C apart - {char name[0x200]; u32 max; u32 min; u32 value},
 * built by the static initialiser 0x24D960, read through the vtable 0x2F8660 by a menu the retail build no
 * longer has. Only the entries some code still reads (absolute value reads in the retail XBE, below) do anything. */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/ctrl.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/power.h>
#include <psp2/appmgr.h>                 /* ideas_1129 RESTART NOW: sceAppMgrLoadExec */
#include <psp2/kernel/threadmgr.h>       /* ideas_1129 RESTART NOW: sceKernelDelayThread */
#include <malloc.h>
#include "xk.h"
#include "xk_fixdt.h"   /* R443 (port, 11-15): FIXED DT: the replay clock V (weak until the package is linked) */
#include "dpl_menu.h"
#include "dpl_safefile.h"   /* ideas_1129 SAFE SAVE (vita/): options.txt written whole or not at all, read with its fallbacks */
#if __has_include("dpl_build_tag.h")
#include "dpl_build_tag.h"   /* r386: written by the build script: the revision */
#else
#define DPL_BUILD_TAG "R?"
#endif
#if defined(DPL_LAYOUT_INLINE)
#define DPL_BUILD_LABEL DPL_BUILD_TAG " INLINE"
#else
#define DPL_BUILD_LABEL DPL_BUILD_TAG
#endif

void xk_os_log(const char *fmt, ...);
#define MLOG(...) xk_os_log("[menu] " __VA_ARGS__)
#define OPTIONS_FILE "ux0:data/DPLVita/options.txt"

/* knobs other files provide: absent (weak, unresolved) means the option isn't offered */
extern float dpl_traffic_scale __attribute__((weak)), dpl_ped_scale __attribute__((weak));   /* decomp 0xBCFD0 row */
extern void dpl_density_reapply(void) __attribute__((weak));
extern int dpl_par_enabled __attribute__((weak));                                           /* dpl_par.c */
extern float dpl_tick_cap_s __attribute__((weak));                                          /* the main loop row */
extern uint32_t dpl_tick_split __attribute__((weak)), dpl_render_split __attribute__((weak)), dpl_veh_split __attribute__((weak)),
                dpl_rec_split __attribute__((weak)), dpl_mat_split __attribute__((weak)), dpl_draw_timing __attribute__((weak));
extern uint32_t dpl_slot3_split __attribute__((weak)), dpl_fxlist_split __attribute__((weak)),   /* M6 (11-16): VIEW TRAVERSAL SPLIT, */
                dpl_sky_split __attribute__((weak));   /* the slot-3 / FX list / sky timed copies (generated = 1: DECOMP TIMERS owns them) */
extern uint32_t dpl_cam_split __attribute__((weak)), dpl_heap_split __attribute__((weak)),   /* M6 (11-29) TIMED-COPY CENSUS: */
                dpl_imgfind_timing __attribute__((weak)), dpl_enterlog_sites __attribute__((weak));   /* 4 copies nothing set: DECOMP TIMERS */
extern uint32_t dpl_params_split __attribute__((weak));    /* dpl_drawcall_hle.c (decomp section 50): the setters' site timers */
extern int dpl_reflections_off __attribute__((weak));                                       /* DplMaterialAmountsApply */

/* ---- the developer table ---------------------------------------------------------------------------- */
#define TW_BASE 0x3E50D0u
#define TW_STRIDE 0x20Cu
#define TW_N 68
/* entries whose value (+0x208) some retail code reads by address (0x25AFD0 hyperlow sizes, 0x25E570 statics' LOD
 * and shadow culling, 0x24B459 soft shadows, 0x24C1E0 back buffer scale, 0x25AA60 / 0x259557 glow, 0x25AB30
 * specular / road shine / gamma / night emissive, 0x24FF70 untextured, 0x248EE0 GPU timings, 0x265400.. pix
 * debugging, 0x2611AE fog); the rest are unread in retail */
static const uint8_t k_tw_live[TW_N] = {
    1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1, 0,0,0,0, 1,1, 0, 1, 0,0, 1,1,1,
    0,0,0,0,0,0,0,0, 1, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0 };
static int g_tw_ok;                        /* the table is built (its first name is there) */
static uint32_t g_tw_orig[TW_N];           /* the game's values when first seen */
static uint32_t g_tw_val[TW_N];
static uint8_t g_tw_set[TW_N];             /* overridden: written at every frame boundary */
static uint8_t g_tw_was[TW_N];             /* overridden at the last boundary (a reset writes the original once) */
static int tw_valid(void) { return X_M8(TW_BASE) == 'm' && X_M8(TW_BASE + 1) == 'i' && X_M8(TW_BASE + 2) == 'n'; }
static uint32_t tw_rec(unsigned i) { return TW_BASE + i * TW_STRIDE; }
static void tw_name(unsigned i, char *out, unsigned cap)
{
    unsigned k = 0;
    if (g_tw_ok) for (; k + 1 < cap; ++k) { uint8_t ch = X_M8(tw_rec(i) + k); if (!ch) break; out[k] = ch < 0x20 || ch > 0x7E ? '?' : (char)ch; }
    out[k] = 0;
}
static int32_t tw_max(unsigned i) { return (int32_t)X_M32(tw_rec(i) + 0x200u); }
static int32_t tw_min(unsigned i) { int32_t m = (int32_t)X_M32(tw_rec(i) + 0x204u), o = (int32_t)g_tw_orig[i]; return o < m ? o : m; }
static int lowlod_off(void);
static void tw_set(unsigned i, uint32_t v);
static void tw_capture(void)
{
    if (g_tw_ok || !tw_valid()) return;
    g_tw_ok = 1;
    for (unsigned i = 0; i < TW_N; ++i) {
        g_tw_orig[i] = X_M32(tw_rec(i) + 0x208u);
        if (!g_tw_set[i]) g_tw_val[i] = g_tw_orig[i];
    }
    if (!g_tw_set[2] && lowlod_off()) tw_set(2u, 0u);
    MLOG("developer table at %08X found (%u entries)\n", TW_BASE, TW_N);
}
static void tw_apply(void)
{
    if (!g_tw_ok) return;
    for (unsigned i = 0; i < TW_N; ++i) {
        if (g_tw_set[i]) X_W32(tw_rec(i) + 0x208u) = g_tw_val[i];
        else if (g_tw_was[i]) X_W32(tw_rec(i) + 0x208u) = g_tw_orig[i];
        g_tw_was[i] = g_tw_set[i];
    }
}
static void tw_set(unsigned i, uint32_t v) { g_tw_val[i] = v; g_tw_set[i] = v != g_tw_orig[i]; }
/* ROAD SHINE (GPU backend 12-24, gxm107, research/gpu_roadshine_1224, ADD96 BA455; the user found the entries). The table's entries 21..23 (Road Shine red / green / blue) at 0: 0x25AB30 takes the shine from the
 * time of day (three floats at 0x3DFF44: 0.30 by day, 0.16 at night, near 0 at dusk); not 0: it takes entry / max. So the row writes entry = the game's own shine x 2 or 3 at every frame boundary, one frame behind
 * the clock: it follows the time of day. GAME (0) writes nothing. A value set by hand on the DEV TABLE page wins, as before: the row then does nothing (row_idle). Roads and water; the other surfaces read the
 * floats themselves (0x25E200) and stay the game's. A colour in the constants: no draw, no shader more. */
#define SHINE_TW 21u
#define SHINE_ENV 0x3DFF44u
int dpl_road_shine = 0;                    /* the row: 0 GAME, 1 STRONG x2, 2 EXTRA x3 */
static int shine_dev(void) { return g_tw_set[SHINE_TW] || g_tw_set[SHINE_TW + 1u] || g_tw_set[SHINE_TW + 2u]; }
static void shine_apply(void)              /* right after tw_apply */
{
    static int wrote;
    if (!g_tw_ok || (!dpl_road_shine && !wrote)) return;
    const int on = dpl_road_shine && !shine_dev();
    for (unsigned k = 0; k < 3u; ++k) {
        const unsigned i = SHINE_TW + k;
        if (on) {
            const float mx = (float)tw_max(i), x = X_MF32(SHINE_ENV + 4u * k) * (float)(1 + dpl_road_shine) * mx + 0.5f;
            X_W32(tw_rec(i) + 0x208u) = !(x >= 1.0f) ? 0u : x < mx ? (uint32_t)x : (uint32_t)tw_max(i);   /* 0 (also from a NaN): the game's own */
        } else if (!g_tw_set[i]) X_W32(tw_rec(i) + 0x208u) = g_tw_orig[i];
    }
    wrote = on;
}

/* ---- options ----------------------------------------------------------------------------------------- */
enum { PG_PERF, PG_PORT, PG_SPEC, PG_CHEAT, PG_NAT, PG_DBG, PG_DEV, PG_N, PG_ESSENTIAL = PG_NAT };   /* port (12-24, the user): SPECIAL, NATIVE & DECOMP; MENU PAGES = ESSENTIAL shows the pages before PG_ESSENTIAL */
static const char *const k_pages[PG_N] = { "PERFORMANCE", "PORT", "SPECIAL", "CHEATS", "NATIVE & DECOMP", "DEBUG", "DEV TABLE" };
static const char *const k_pages8[PG_N] = { "PERF", "PORT", "SPECIAL", "CHEATS", "NATIVE", "DEBUG", "DEV" };   /* the port's 8 px font at 16: seven tabs in 960 */
enum { K_BOOL, K_INT, K_CHOICE, K_INFO, K_HEAD };   /* K_INFO: shows info() as labels[...]; never changed, saved or applied;
                                                       K_HEAD: a group's header on the DEBUG page (page_opts, never in g_opts) */
typedef struct opt {
    const char *key, *name, *help;
    uint8_t page, kind;
    int16_t min, max, step, dflt;
    const char *const *labels;                       /* K_CHOICE: one per value min..max */
    void (*apply)(int v, int changed);               /* frame boundary, game thread */
    int (*avail)(void);                              /* 0: not in this build */
    int v, was;
    int sync;                                        /* applied every frame, its default too (the renderer may start otherwise) */
    int (*info)(void);                               /* K_INFO: the label index to show now */
} opt_t;

static const char *const k_pct[] = { "OFF", "25%", "50%", "75%", "100%" };
static const char *const k_cap[] = { "0.10 S (GAME)", "0.08 S", "0.06 S", "0.04 S" };
static const float k_cap_s[] = { 0.10f, 0.08f, 0.06f, 0.04f };
static const char *const k_fixdt[] = { "OFF", "1/30 S", "1/60 S", "1/20 S" };   /* E5 FIXED DT: the game's step each frame */
static const int k_fixdt_hz[] = { 0, 30, 60, 20 };

static int have_density(void) { return &dpl_traffic_scale && &dpl_ped_scale; }
static int have_par(void) { return &dpl_par_enabled != NULL; }
/* port (12-22, BA356 3): SPECIAL CONFIGURATIONS' Worker threads OFF (env.txt DPL_PAR=0): no typed worker is ever made, so the vehicle job and every other
 * helper's work stay on core 0. The user met it by accident (R475, 0 of 18,917 frames on the job): said in the menu and in the log */
static int workers_off(void) { static int v = -1; if (v < 0) { const char *e = getenv("DPL_PAR"); v = e && atoi(e) == 0; } return v; }
static int have_cap(void) { return &dpl_tick_cap_s != NULL; }
static int have_fixdt(void) { return &dpl_fixdt_hz != NULL; }
static void ap_fixdt(int v, int changed) { (void)changed; if (&dpl_fixdt_hz) dpl_fixdt_hz = k_fixdt_hz[v & 3]; }   /* from the next QPC call */
static int have_timers(void) { return &dpl_tick_split || &dpl_render_split || &dpl_veh_split || &dpl_rec_split; }
static int have_tw(void) { return g_tw_ok; }
static int always(void) { return 1; }

static void ap_traffic(int v, int changed)
{
    dpl_traffic_scale = (float)v * 0.25f;
    if (changed && dpl_density_reapply) dpl_density_reapply();
}
/* r320 (dpl_wma_hle.c): the prototype's music from ux0:data/DPLVita/proto_music/, from the next track */
extern int dpl_music_proto __attribute__((weak));
static const char *const k_music_l[] = { "RETAIL", "PROTOTYPE" };
static int have_music(void) { return &dpl_music_proto != NULL; }
/* r331: 2 RETAIL + PROTO - retail's recordings plus the prototype's cut songs in the free playlist slots (dev tools' row
 * for the index lookup 0x1D7600, switch dpl_music_cuttracks; dpl_wma_hle.c streams them) */
static const char *const k_music3_l[] = { "RETAIL", "PROTOTYPE", "RETAIL + PROTO" };
extern int dpl_music_cuttracks __attribute__((weak));
extern void dpl_music_cut_refresh(void) __attribute__((weak));   /* dpl_wma_hle.c: the eras with a playable cut song */
static void ap_music(int v, int changed)
{
    (void)changed; dpl_music_proto = v;
    if (&dpl_music_cuttracks) dpl_music_cuttracks = v == 2;
    if (dpl_music_cut_refresh) dpl_music_cut_refresh();
}
extern int dpl_video_proto __attribute__((weak));   /* r322 (dpl_bink_hle.c): the prototype's movies from ux0:data/DPLVita/proto/ */
static int have_videos(void) { return &dpl_video_proto != NULL; }
static void ap_videos(int v, int changed) { (void)changed; dpl_video_proto = v != 0; }
/* r329, the user 10-26: how this menu opens - 0 SELECT + CIRCLE or the corner tap, 1 SELECT + CIRCLE only, 2 never (the
 * game gets SELECT at once; set back from SPECIAL CONFIGURATIONS before boot) */
int dpl_menu_access = 0;
static const char *const k_access_l[] = { "BUTTONS + CORNER TAP", "BUTTONS ONLY", "OFF" };
static void ap_access(int v, int changed) { (void)changed; dpl_menu_access = v; }
/* port (12-24, the user): the menu's pages - 0 FULL, 1 ESSENTIAL (without NATIVE & DECOMP, DEBUG, DEV TABLE; their rows keep their values). Also SPECIAL CONFIGURATIONS' In-game
 * menu row (OFF / ESSENTIAL / FULL). From the next open on */
int dpl_menu_level = 0;
static const char *const k_mlevel_l[] = { "FULL", "ESSENTIAL" };
static void ap_mlevel(int v, int changed) { (void)changed; dpl_menu_level = v != 0; }
static int g_npages = PG_N;                             /* set at each open */
extern int dpl_dialog_proto;                         /* port (12-24): dpl_wma_hle.c, the prototype's spoken lines */
extern int dpl_dialog_have(void);                    /* its files are there (looked at once) */
static void ap_dialog(int v, int changed) { (void)changed; dpl_dialog_proto = v != 0; }
extern int dpl_log_file __attribute__((weak));   /* r332: vita/dpl_log.c, the copy of the log on the card */
static int have_logfile(void) { return &dpl_log_file != NULL; }
static void ap_logfile(int v, int changed) { (void)changed; dpl_log_file = v != 0; }
/* PO-21 (port, 12-14): LOG SPACE AHEAD - vita/dpl_log.c; the boot itself reads the saved row (vita/dpl_main.c opt_saved), this only shows and saves it */
extern int dpl_log_ahead __attribute__((weak));
static int have_logahead(void) { return &dpl_log_ahead != NULL; }
static void ap_logahead(int v, int changed) { (void)changed; dpl_log_ahead = v != 0; }
/* R457 (port, 11-22): COMPILE SHADERS AT BOOT - vita/dpl_settings.c's dpl_shader_bootcompile (int, initializer 1 =
 * this row's default, ON since 12-26: players' wish). ON: at the first start of a NEW eboot (its stamp not in the shader folder's v2/shaderboot.txt)
 * SPECIAL CONFIGURATIONS' COMPILE SHADERS runs before the game (every recorded program's shaders through the new
 * translator into the cache; CIRCLE stops it). Read from options.txt before the game, so a change acts at the next
 * start; the apply keeps the global equal to the row for the switch check. */
extern int dpl_shader_bootcompile __attribute__((weak));
static int have_shaderboot(void) { return &dpl_shader_bootcompile != NULL; }
static void ap_shaderboot(int v, int changed) { (void)changed; dpl_shader_bootcompile = v != 0; }
static void ap_peds(int v, int changed)
{
    dpl_ped_scale = (float)v * 0.25f;
    if (changed && dpl_density_reapply) dpl_density_reapply();
}
extern int dpl_ped_fill_skip __attribute__((weak));   /* P2 (10-30): the 0 % density trap's fix (dpl_pedfill.c) */
static int have_pedfill(void) { return &dpl_ped_fill_skip != NULL; }
static void ap_pedfill(int v, int changed) { (void)changed; dpl_ped_fill_skip = v != 0; }
/* the full-detail budget [0x310F84] (30): 0x231E00's full-detail picks past it get the low-detail meshes (flag 4) */
static void ap_lodbudget(int v, int changed) { (void)changed; X_W32(0x310F84u) = (uint32_t)v; }
/* developer-table knobs on the performance page: written through the table's own override */
static void tw_knob(unsigned i, int v, int changed) { if (changed && g_tw_ok) tw_set(i, (uint32_t)v); }
static void ap_lowlod(int v, int changed) { tw_knob(2, v, changed); }      /* "Use high lod for low lod statics" (0x25E570) */
static void ap_softsh(int v, int changed) { tw_knob(14, v, changed); }     /* "Soft shadows" (0x24B459) */
static void ap_glow(int v, int changed) { tw_knob(8, v, changed); }        /* "Glow filter pass count" (0x25AA60) */
/* GLOW EFFECT: the post-process glow (the coordinator traced census draws 704-714 to it: the filter passes into render
 * targets 0x3E00F4 / 0x3E010C and the additive composite) - off sets tweak 12 "Glow final blend" to 0, on puts back the
 * value the game had */
static void ap_bloom(int v, int changed) { if (changed && g_tw_ok) tw_set(12u, v ? g_tw_orig[12] : 0u); }
/* CAR SMOKE (r207): the cars' smoke is three emitter lists of the effects object [[0x339AB8]+4], drawn by 0x11EAB0 (the
 * coordinator's timed copy dpl_fxsplit_hle.c): tyre +0x2284 (the rear wheels), engine +0x21D0 (damaged cars), exhaust
 * +0x21FC (most likely). Off: that list reads as empty in the draw - the emitters keep simulating, so the smoke is back
 * at once when switched on. CAR SMOKE switches the three together; the three rows each one alone. (The r199 spawn rows'
 * block list, dpl_fx_car_smoke, never saw these smokes: it stays at its default.) */
extern int dpl_fx_tyre_smoke __attribute__((weak)), dpl_fx_engine_smoke __attribute__((weak)),
           dpl_fx_exhaust_smoke __attribute__((weak));
static int g_smoke_all = 1, g_smoke_tyre = 1, g_smoke_engine = 1, g_smoke_exhaust = 1;
static int have_fx(void) { return &dpl_fx_tyre_smoke != NULL && &dpl_fx_engine_smoke != NULL && &dpl_fx_exhaust_smoke != NULL; }
static void smoke_apply(void)
{
    dpl_fx_tyre_smoke = g_smoke_all && g_smoke_tyre;
    dpl_fx_engine_smoke = g_smoke_all && g_smoke_engine;
    dpl_fx_exhaust_smoke = g_smoke_all && g_smoke_exhaust;
}
static void ap_carsmoke(int v, int changed) { (void)changed; g_smoke_all = v; smoke_apply(); }
static void ap_tyresmoke(int v, int changed) { (void)changed; g_smoke_tyre = v; smoke_apply(); }
static void ap_enginesmoke(int v, int changed) { (void)changed; g_smoke_engine = v; smoke_apply(); }
static void ap_exhaustsmoke(int v, int changed) { (void)changed; g_smoke_exhaust = v; smoke_apply(); }
/* PHYSICS MEMO: the physics area's batch 8 (dpl_physics_memo.c): node-point results reused when the inputs repeat */
extern int dpl_phys_memo __attribute__((weak));
static int have_physmemo(void) { return &dpl_phys_memo != NULL; }
static void ap_physmemo(int v, int changed) { (void)changed; dpl_phys_memo = v; }
/* The environment options (the coordinator's RE, 2026-10-20): the time-of-day manager [0x339BC4] blends the applied
 * environment (manager + 0x22D0, 0x264 bytes) every simulation tick (0xBD780 -> 0xB75A0 -> 0xB70D0), and the
 * traversal's light code and the renderer read it through the manager's accessors (0xB69E0 ambient, 0xB69F0 / 0xB6A00
 * directional colour / vector, 0xB6A60 sun-moon colour). dpl_menu_frame_start writes the options' values over it at the
 * render frame's start (DplRenderFire, after the ticks, before the traversal); the next tick puts the game's back, so an
 * option turned off is undone at once. The draw passes never read the manager (the coordinator measured 0 dwords on
 * vita_2): they take the environment from the traversal's records, so FRAME AND TICKS keeps the poked values too. */
static int g_world_light, g_light_glow = 1;
static const char *const k_wlight_l[] = { "GAME (TIME OF DAY)", "FLAT", "SOFT" };
static void ap_wlight(int v, int changed) { (void)changed; g_world_light = v; }
/* FLAT LIGHTING (r270, dpl_render_vgl.c dpl_flat_light): the 3D draws' vertex colours (the baked shading and the
 * time-of-day tint) replaced by one brightness - the base for the port's own lighting; SHADOWS OFF for no shadows */
extern int dpl_flat_light __attribute__((weak));
static const char *const k_flat_l[] = { "OFF (THE GAME'S)", "50%", "75%", "100%" };
static int have_flat(void) { return &dpl_flat_light != NULL; }
static void ap_flat(int v, int changed) { (void)changed; if (v >= 0 && v <= 3) dpl_flat_light = v; }
/* SKY (r210): the coordinator's timed copy of the sky renderer 0x1A3BB0 (dpl_skysplit_hle.c) - its calls gated: the dome
 * 0x1A3150 (dpl_sky_dome), the cloud layer 0x1A3390 (dpl_sky_clouds), the sun / moon sprite 0x1A3570 (dpl_sky_sun). SKY
 * switches the three together, the rows each one alone. (The r205-r208 pokes of the sun's flags, size and colour went: the
 * size and colour are worked out at tick time from the keyframes, so a frame-start poke never reached the sprite.) */
extern int dpl_sky_dome __attribute__((weak)), dpl_sky_clouds __attribute__((weak)), dpl_sky_sun __attribute__((weak));
static int g_sky_all = 1, g_sky_dome = 1, g_sky_clouds = 1, g_sky_sun = 1;
static int have_sky(void) { return &dpl_sky_dome != NULL && &dpl_sky_clouds != NULL && &dpl_sky_sun != NULL; }
extern float dpl_snow_dim;  /* GPU backend (12-25, gxm110): the night's light on the ground over the light now, for the snow (written below, read by the render) */
extern int dpl_rain_live;   /* GPU backend (12-23, gxm97): the render: this frame rains */
extern int dpl_movie_live; extern float dpl_movie_k;   /* port (12-26, research/port_movielight_1226): MOVIE LIGHT: the render: this frame has it; how much, 1 by day .. 0 at night (written with the light below) */
extern int dpl_movie_light, dpl_saturation, dpl_night_light, dpl_pic_live; extern float dpl_night_mid;   /* port (12-26, research/port_look_1226): the three rows; the render: this frame has 1 | 2 | 4 of them; NIGHT LIGHT's part in the picture */
#define MOVIE_DAY (dpl_movie_live && dpl_movie_k >= 0.5f)
static void sky_apply(void)
{
    dpl_sky_dome = g_sky_all && g_sky_dome;
    dpl_sky_clouds = g_sky_all && g_sky_clouds && !dpl_rain_live && !MOVIE_DAY;   /* gxm97 RAIN: our clouds are on the dome */
    dpl_sky_sun = g_sky_all && g_sky_sun && !dpl_rain_live;
}
static void ap_sky(int v, int changed) { (void)changed; g_sky_all = v; sky_apply(); }
static void ap_skydome(int v, int changed) { (void)changed; g_sky_dome = v; sky_apply(); }
static void ap_skyclouds(int v, int changed) { (void)changed; g_sky_clouds = v; sky_apply(); }
static void ap_skysun(int v, int changed) { (void)changed; g_sky_sun = v; sky_apply(); }
static int never(void) { return 0; }   /* rows held back: they change nothing on the device yet */
static void ap_lglow(int v, int changed) { (void)changed; g_light_glow = v; }
extern int dpl_lamp_glows __attribute__((weak));   /* dpl_render_vgl.c (r213): the lamps' halos (0x314FE0's additive quads) */
extern int dpl_car_glows __attribute__((weak));    /* dpl_render_vgl.c (r213): the cars' light glows (vertex program 0x318440) */
static int have_lampglow(void) { return &dpl_lamp_glows != NULL; }
static void ap_lampglow(int v, int changed) { (void)changed; dpl_lamp_glows = v; }
static int have_carglow(void) { return &dpl_car_glows != NULL; }
static void ap_carglow(int v, int changed) { (void)changed; dpl_car_glows = v; }
extern int dpl_vcolor_clamp __attribute__((weak));  /* dpl_render_vgl.c (r213): the vertex light clamped to 1 as on the Xbox */
static int have_vclamp(void) { return &dpl_vcolor_clamp != NULL; }
static void ap_vclamp(int v, int changed) { (void)changed; dpl_vcolor_clamp = v; }
/* gxm18 (dpl_render_vgl.c): a PROJECT2D texture stage read at xy / w only where the vertex program writes that
 * coordinate's w (the headlight); 0 = every one, as r336. Applied when the row changes (and once at boot), so rtrig
 * projw= holds. In the programs' key: switching rebuilds them. */
extern int dpl_proj_written __attribute__((weak));
static int have_projw(void) { return &dpl_proj_written != NULL; }
static void ap_projw(int v, int changed)
{
    static int applied = -1;
    if (!changed && applied == v) return;
    dpl_proj_written = v != 0;
    applied = v;
}
/* gxm23: DECAL DEPTH BIAS (dpl_render_vgl.c): the NV2A polygon offset (D3DRS_ZBIAS, xd3d_state.po_*) as GXM's depth
 * bias - windows, graffiti and other decals on walls. 0 off (as before), 1 the Xbox's values, 2 / 3 their units x4 / x16,
 * 4 both negated (the sign check) */
extern int dpl_zbias __attribute__((weak));
static int have_zbias(void) { return &dpl_zbias != NULL; }
static void ap_zbias(int v, int changed) { (void)changed; dpl_zbias = v; }
static const char *const k_zbias_l[] = { "OFF", "GXM", "VIEWPORT", "TEST: DECALS ON TOP" };
extern int dpl_zbias_u __attribute__((weak));
extern int dpl_zbias_f __attribute__((weak));
static int have_zbiasu(void) { return &dpl_zbias_u != NULL; }
static int have_zbiasf(void) { return &dpl_zbias_f != NULL; }
static void ap_zbiasu(int v, int changed) { (void)changed; dpl_zbias_u = v; }
static void ap_zbiasf(int v, int changed) { (void)changed; dpl_zbias_f = v; }
static const char *const k_zbiasu_l[] = { "X1", "X4", "X16", "X64", "X256", "X1024" };
static const char *const k_zbiasf_l[] = { "X0", "X1", "X4", "X16", "X64", "X256" };
/* SHADOW VOLUME BIAS (GPU backend, 12-15, gxm79 / GPU-27): dpl_render_vgl.c's int dpl_vol_bias, read once a draw; NOT EXACT when
 * not OFF. A plain extern: the render is in every eboot. */
extern int dpl_vol_bias;
static const char *const k_volbias_l[] = { "OFF", "NEAR X16", "NEAR X64", "NEAR X256", "NEAR X1024", "NEAR X4096", "FAR X64 (TEST)" };
static int have_volbias(void) { return 1; }
static void ap_volbias(int v, int changed) { (void)changed; dpl_vol_bias = v < 0 ? 0 : v > 6 ? 6 : v; }
extern int xgl_freuse __attribute__((weak));
static int have_freuse(void) { return &xgl_freuse != NULL; }
static void ap_freuse(int v, int changed) { (void)changed; xgl_freuse = v; }
/* gxm53 (GPU-backend session, 11-22; R455): VIEWPORT HALF PIXELS - gxm/xgl_draw.c xgl_vp_exact (int, initializer 1 = this
 * row's default; the render does not read it: it reads only the per-frame latch xgl_vp_live, a strong extern). 1:
 * send_viewport's scale is exactly half the viewport's width / height (the NV2A's c-38 / c-37 and GL's rule); 0: the
 * integer halves w >> 1 / h >> 1 (vitaGL's rule, before gxm53: an odd-sized viewport squeezed by up to a pixel).
 * gxm53 rev 3 LATCHES it once a frame at the swap (vp_latch from xgl_draw_swapped, which xgl_core.c's vglSwapBuffers
 * calls): the halves send_viewport uses and xgl_vp_live for BOUNDS DROP, so a change acts at the next swap (the
 * coordinator 11-22: live only at the next swap). BOUNDS DROP stands down while xgl_vp_live is 0: the integer halves,
 * and before the first swap. env.txt DPL_VP_EXACT=0 still sets 0 once, at the first latch (gxm53's before / after
 * shot): the menu writes the switch only off its default or on a change, so with the row ON that 0 stands, the row
 * shows ON and the 5 s switch check logs a [fail] line for vpexact; set this row OFF instead (saved). No rtrig key, no
 * A/B ROW entry (the coordinator 11-22 Q2). */
extern int xgl_vp_exact __attribute__((weak));
static int have_vpexact(void) { return &xgl_vp_exact != NULL; }
static void ap_vpexact(int v, int changed) { (void)changed; xgl_vp_exact = v != 0; }
/* H6 (GPU-backend session, 11-25; R458): VIEWPORT RESET ON TARGET SWITCH - xita/recomp/kernel/xd3d.c xd3d_vp_reset_rt
 * (int, initializer 1 = this row's default ON). ON: every SetRenderTarget leaves the viewport the whole target, as the
 * XDK's 0x294E20 does (the SPEED BLUR + GLOW chain's 128x128 targets drew through the old viewport: the magnified
 * corner); OFF: the old HLE (the viewport inherited). Read at each SetRenderTarget, so a change acts at the next one.
 * SAVED; no rtrig key; no A/B ROW entry (the coordinator 11-27, Q4). Not a dpl_* name: bootdflt.py does not follow it,
 * so its boot default is checked by hand. */
extern int xd3d_vp_reset_rt __attribute__((weak));
static int have_vpreset(void) { return &xd3d_vp_reset_rt != NULL; }
static void ap_vpreset(int v, int changed) { (void)changed; xd3d_vp_reset_rt = v != 0; }
static const char *const k_freuse_l[] = { "OFF", "ON", "VERIFY" };
/* gxm46 (GPU-backend session, 11-17; R449): ALPHA TEST ELISION - dpl_render_vgl.c dpl_atest_elide (int, initializer 0 = this
 * row's default). 1: a draw whose GREATER / GEQUAL alpha test can't fail anywhere on it is drawn with its program's no-test
 * variant (render thread, exec_draw; the same picture by construction). 2 = COUNT: decided and counted, every draw keeps its
 * test (the 5 s "ALPHA TEST ELISION" line). Applied when the row changes (and once at boot), so rtrig aelide= holds. SAVED,
 * like freuse. NOT WITH DRAW SERIES (BA363, 12-22): 1 and 2 turn its short path off (gxm/series.inc), ~9.4 us a joined draw on core 1 (R475). */
extern int dpl_atest_elide __attribute__((weak));
static const char *const k_aelide_l[] = { "OFF", "ON", "COUNT (TEST)" };
static int have_aelide(void) { return &dpl_atest_elide != NULL; }
static void ap_aelide(int v, int changed)
{
    static int applied = -1;
    if (!changed && applied == v) return;
    dpl_atest_elide = v < 0 ? 0 : v > 2 ? 2 : v;
    applied = v;
}
extern int xgl_gputime __attribute__((weak));   /* gxm28 gxm/xgl_core.c: scenes timed by fragment notifications */
static int have_gputime(void) { return &xgl_gputime != NULL; }
static void ap_gputime(int v, int changed) { (void)changed; xgl_gputime = v; }
extern int dpl_skip_undrawn __attribute__((weak));   /* gxm28 dpl_render_vgl.c: draws reading an offscreen target never drawn */
static int have_skipundrawn(void) { return &dpl_skip_undrawn != NULL; }
static void ap_skipundrawn(int v, int changed) { (void)changed; dpl_skip_undrawn = v; }
static const char *const k_skipundrawn_l[] = { "OFF", "ALL TEXTURES", "ANY TEXTURE" };
extern int dpl_glow_real __attribute__((weak));   /* gxm31 dpl_render_vgl.c: the glow / speed-blur targets drawn */
static int have_glowreal(void) { return &dpl_glow_real != NULL; }
/* GLOW, SPEED BLUR (GPU backend 12-24, gxm108, research/gpu_ownfx_1224, ADD96 BA445 / BA455, the user's ask): our own, dpl/gxm/ownfx.inc's int dpl_own_glow and dpl_own_blur, exported, initializers 0 and 1 = the rows' defaults (the blur ON since gxm109, the user).
 * Read at each frame's chain; NOT EXACT (the game's look, its draws left out as with OFF). Never beside the game's own chain: with either ON dpl_glow_real is 0 and SPEED BLUR + GLOW is grey (row_idle); its saved value stays */
extern int dpl_own_glow, dpl_own_blur;
static int g_glowreal_row;
static void glow_one(void) { dpl_glow_real = dpl_own_glow | dpl_own_blur | dpl_pic_live ? 0 : g_glowreal_row; }   /* port (12-26): MOVIE LIGHT's curve, SATURATION and NIGHT LIGHT are in our own last copy too */
static void ap_glowreal(int v, int changed) { (void)changed; g_glowreal_row = v; glow_one(); }
static void ap_ownglow(int v, int changed) { (void)changed; dpl_own_glow = v != 0; glow_one(); }
static void ap_ownblur(int v, int changed) { (void)changed; dpl_own_blur = v != 0; glow_one(); }
static const char *const k_glowreal_l[] = { "OFF", "SPEED BLUR", "ALL" };
extern int dpl_wall_lights __attribute__((weak));   /* dpl_render_vgl.c (r214): the baked lamp light on walls and streets */
static int have_walllight(void) { return &dpl_wall_lights != NULL; }
static void ap_walllight(int v, int changed) { (void)changed; dpl_wall_lights = v; }
extern int dpl_floor_lights __attribute__((weak));  /* dpl_render_vgl.c (r216): the ground's baked light (lamp pools) */
static int have_floorlight(void) { return &dpl_floor_lights != NULL; }
static void ap_floorlight(int v, int changed) { (void)changed; dpl_floor_lights = v; }
/* OFFLOAD: VIEW SWAP TEST (r213; the coordinator's dpl_offload_viewswap_test, dpl_lod_offload_hle.c): the car bug's
 * next bisect - while the region draws, the saved slot objects of views 0-3 are swapped in (bits: 1 the camera
 * +0x1E0..+0x220, 2 the view part +0x80..+0x5A0, 4 the head +0..+0x80, 8 FOV / aspect +0x478..+0x480). Only valid
 * where the game thread waits for the region: DRAW AFTER THE FRAME with a post position (213), or SYNC. */
/* TICK THREAD (Phase 4; the coordinator's DplScheduler row 0x1DB630 and its switch dpl_tick_mode, dpl_tick.c the
 * port's side): OFF = the scheduler as the lift; SYNC TEST = each call's batch before the render step runs on core 2
 * while core 0 waits (the plumbing test: a second guest context, the HLEs on another core). ON (overlapped) comes when
 * the game-state snapshot is done. The row shows only when the row's switch is in the build. */
extern int dpl_tick_mode __attribute__((weak));
static int have_tickmode(void) { return &dpl_tick_mode != NULL; }
/* r232: + ORDER TEST (mode 3: the overlap's order on core 0, no thread - a check) and ON (mode 2, the batch on core 2
 * beside the frame on its snapshot; only in builds with per-context page tables, XV_CTX_XPT). The menu's value ->
 * the row's mode: OFF 0, SYNC TEST 1, ORDER TEST 3, ON 2. Applied at the frame start (dpl_menu_frame_ctx), leaving ON
 * through dpl_tick_on_finish (the batch in flight joined). */
static const char *const k_tickmode_l[] = { "OFF", "SYNC TEST", "ORDER TEST", "ON" };
static const int k_tickmode_v[] = { 0, 1, 3, 2 };
#if defined(XV_CTX_XPT)
enum { TICKMODE_MAX = 3 };
#define TICKMODE_HELP "ON: TICKS ON CORE 2 DURING THE FRAME (EXPERIMENT). SYNC TEST: CORE 0 WAITS. OFF AT BOOT"
#else
enum { TICKMODE_MAX = 2 };
#define TICKMODE_HELP "SYNC TEST: THE GAME'S TICKS RUN ON CORE 2 WHILE CORE 0 WAITS (A TEST). OFF AT BOOT"
#endif
extern void dpl_tick_on_finish(xctx *c) __attribute__((weak));
static int g_tickmode_req = -1;
static void ap_tickmode(int v, int changed) { (void)changed; if (v >= 0 && v <= TICKMODE_MAX) g_tickmode_req = k_tickmode_v[v]; }
static void tickmode_frame(xctx *c)
{
    if (g_tickmode_req < 0 || !&dpl_tick_mode) return;
    const int want = g_tickmode_req;
    g_tickmode_req = -1;
    if (want == dpl_tick_mode) return;
    if (dpl_tick_mode == 2 && dpl_tick_on_finish) dpl_tick_on_finish(c);   /* the batch in flight joined first */
    {   /* into ON: its one-time set-up (the game stack, the stack exclusions, the live image pages) before any batch */
        extern void dpl_tick_on_prepare(void) __attribute__((weak));
        if (want == 2 && dpl_tick_on_prepare) dpl_tick_on_prepare();
    }
    MLOG("tick thread mode %d -> %d\n", dpl_tick_mode, want);
    dpl_tick_mode = want;
}
/* CULL SPLIT (r221; recchain 6, decomp/dpl_cull_hle.c): times the batch cull's sites (serial cull, parallel set-up, part
 * 0, the wait for the workers, join, serial reruns, record adds) for the 5 s line (tcull_250f80 / tcull_251130 /
 * tcull_par). Off: no clock reads. */
/* HEAP LOCK (r231; the coordinator's game heap rows 0x1DF620 / 0x1DF110 / 0x1DF530 / 0x1DF470 / 0x1DF030): the allocator
 * under the port's lock (dpl_tick.c dpl_heap_enter / leave), for the tick thread's ON mode where core 0 and core 2 both
 * allocate. Off: the rows run as the lift. */
extern int dpl_heap_lock __attribute__((weak));
static int have_heaplock(void) { return &dpl_heap_lock != NULL; }
static void ap_heaplock(int v, int changed) { (void)changed; dpl_heap_lock = v; }
/* the heap rows lock in TICK THREAD ON whatever HEAP LOCK says (the coordinator's dpl_heap_hle.c, r240): shown here */
static const char *const k_heapnow_l[] = { "OFF", "ON", "ON (TICK THREAD ON)" };
static int heapnow_state(void) { return &dpl_tick_mode && dpl_tick_mode == 2 ? 2 : dpl_heap_lock ? 1 : 0; }
/* TICK THREAD ON's warm-up (dpl_ticksched_hle.c): learned batches in a row, each run before the frame, before they overlap */
extern uint32_t dpl_tick_on_warm __attribute__((weak));
static const char *const k_tickwarm_l[] = { "0 (TEST: AT ONCE)", "10 BATCHES", "30 BATCHES", "120 BATCHES" };
static const uint32_t k_tickwarm_v[] = { 0, 10, 30, 120 };
static int have_tickwarm(void) { return &dpl_tick_on_warm != NULL && have_tickmode() && TICKMODE_MAX == 3; }   /* ON builds only */
/* after the first warm-up, a miss costs only this many batches before the frame (dpl_ticksched_hle.c, r257) */
extern uint32_t dpl_tick_on_rewarm __attribute__((weak));
static const char *const k_rewarm_l[] = { "3 BATCHES", "10 BATCHES", "30 (AS THE WARM-UP)" };
static const uint32_t k_rewarm_v[] = { 3, 10, 30 };
static int have_rewarm(void) { return &dpl_tick_on_rewarm != NULL && have_tickwarm(); }
/* ALLOW OVERLAP (r263; the coordinator, 2026-10-21): r260x froze 47 s into the overlap - the frame on core 0 runs game
 * logic (the update 0x135000 through its views) beside the batch, and a list both change (0x2EE228, the walk 0x6D340)
 * cannot be merged; an overlapped miss also writes live. int dpl_tick_allow_overlap = 0, not saved: OFF keeps every ON
 * batch before the frame (the warm-up and the re-warm set to never end); ON restores the two rows' choices. */
int dpl_tick_allow_overlap = 0;
static uint32_t g_tickwarm_want = 30u, g_rewarm_want = 3u;   /* the rows' defaults (dpl_ticksched_hle.c's own) */
static void tickwarm_apply(void)
{
    if (&dpl_tick_on_warm) dpl_tick_on_warm = dpl_tick_allow_overlap ? g_tickwarm_want : 0xFFFFFFFFu;
    if (&dpl_tick_on_rewarm) dpl_tick_on_rewarm = dpl_tick_allow_overlap ? g_rewarm_want : 0xFFFFFFFFu;
}
static void ap_tickwarm(int v, int changed) { (void)changed; if (v >= 0 && v <= 3) { g_tickwarm_want = k_tickwarm_v[v]; tickwarm_apply(); } }
static void ap_rewarm(int v, int changed) { (void)changed; if (v >= 0 && v <= 2) { g_rewarm_want = k_rewarm_v[v]; tickwarm_apply(); } }
static void ap_tickoverlap(int v, int changed) { (void)changed; dpl_tick_allow_overlap = v != 0; tickwarm_apply(); }
/* DEFER GAME UPDATE (r264; the coordinator's dpl_slot3split_hle.c + dpl_ticksched_hle.c): in TICK THREAD ON the frame's
 * call of the game update 0x135000 (render slot 3) is recorded and run first in the next batch, on core 2 - the frame
 * then only draws (the order stays ticks k, update k, ticks k+1; the picture shows the state one update older).
 * int dpl_tick_defer_update = 0 (exported there), not saved. */
/* MID-FRAME TICK START (r278; the coordinator's dpl_ticksched_hle.c + dpl_frame_hle.c post point 202 + slot 3's copy):
 * in TICK THREAD ON the batch starts once the frame's update slots (the game update 0x135000 among them) have run, so
 * the frame's tail and its draw passes overlap it; order update k, ticks k. int dpl_tick_on_mid = 0, not saved. With
 * ALLOW OVERLAP off every batch is still the serial kind. */
extern int dpl_tick_on_mid __attribute__((weak));
static int have_tickmid(void) { return &dpl_tick_on_mid != NULL && have_tickwarm(); }
static void ap_tickmid(int v, int changed) { (void)changed; dpl_tick_on_mid = v != 0; }
extern int dpl_tick_defer_update __attribute__((weak));
static int have_deferupd(void) { return &dpl_tick_defer_update != NULL && have_tickwarm(); }
static void ap_deferupd(int v, int changed) { (void)changed; dpl_tick_defer_update = v != 0; }
/* r260 (the coordinator's dpl_ticksched_hle.c): the first warm-up may end with at most this many misses in its last
 * dpl_tick_on_warm batches; 0 = none (the old rule) */
extern uint32_t dpl_tick_on_warm_misses __attribute__((weak));
static const char *const k_warmmiss_l[] = { "0 (NONE)", "2", "4" };
static const uint32_t k_warmmiss_v[] = { 0, 2, 4 };
static int have_warmmiss(void) { return &dpl_tick_on_warm_misses != NULL && have_tickwarm(); }
static void ap_warmmiss(int v, int changed) { (void)changed; if (v >= 0 && v <= 2) dpl_tick_on_warm_misses = k_warmmiss_v[v]; }
/* r259: the snapshot's learning rules (dpl_snap_hle.c) and the draw passes joined before each batch (dpl_offload.c) */
extern int dpl_tick_region_join __attribute__((weak));
extern uint32_t dpl_snap_age __attribute__((weak)), dpl_snap_wmax __attribute__((weak));
extern int dpl_snap_fresh_ok __attribute__((weak));
static int have_regionjoin(void) { return &dpl_tick_region_join != NULL && have_tickwarm(); }
static void ap_regionjoin(int v, int changed) { (void)changed; dpl_tick_region_join = v; }
static const char *const k_snapage_l[] = { "OFF (KEEP PAGES)", "60 BATCHES" };
static const uint32_t k_snapage_v[] = { 0, 60 };
static int have_snapage(void) { return &dpl_snap_age != NULL && have_tickwarm(); }
static void ap_snapage(int v, int changed) { (void)changed; if (v >= 0 && v <= 1) dpl_snap_age = k_snapage_v[v]; }
static const char *const k_snapw_l[] = { "256 PAGES", "512 PAGES", "1024 PAGES" };
static const uint32_t k_snapw_v[] = { 256, 512, 1024 };
static int have_snapw(void) { return &dpl_snap_wmax != NULL && have_tickwarm(); }
static void ap_snapw(int v, int changed) { (void)changed; if (v >= 0 && v <= 2) dpl_snap_wmax = k_snapw_v[v]; }
static int have_freshok(void) { return &dpl_snap_fresh_ok != NULL && have_tickwarm(); }
static void ap_freshok(int v, int changed) { (void)changed; dpl_snap_fresh_ok = v; }
extern uint32_t dpl_cull_split __attribute__((weak));
static int have_cullsplit(void) { return &dpl_cull_split != NULL; }
static void ap_cullsplit(int v, int changed) { (void)changed; dpl_cull_split = (uint32_t)v; }
extern int dpl_params_native __attribute__((weak)), dpl_params_devirt __attribute__((weak));   /* material (r250): the params draws */
static int have_paramsnative(void) { return &dpl_params_native != NULL; }
static void ap_paramsnative(int v, int changed) { (void)changed; dpl_params_native = v; }
static int have_paramsdirect(void) { return &dpl_params_devirt != NULL; }
static void ap_paramsdirect(int v, int changed) { (void)changed; dpl_params_devirt = v; }
extern int dpl_spawn_hoist __attribute__((weak));   /* physics 13 (dpl_physics_hoist.c): 0x234180 out of 0x447A0's agent loop */
static int have_spawnhoist(void) { return &dpl_spawn_hoist != NULL; }
static void ap_spawnhoist(int v, int changed) { (void)changed; dpl_spawn_hoist = v; }
extern uint32_t dpl_cull_native __attribute__((weak));   /* recchain 11 (dpl_cull_hle.c): the batch cull as plain C */
static int have_cullnative(void) { return &dpl_cull_native != NULL; }
static void ap_cullnative(int v, int changed) { (void)changed; dpl_cull_native = (uint32_t)v; }
extern uint32_t dpl_cull_native_one __attribute__((weak));   /* recchain 13 (dpl_cull_hle.c): DplCull's 5 box tests as plain C */
static int have_cullnative1(void) { return &dpl_cull_native_one != NULL; }
static void ap_cullnative1(int v, int changed) { (void)changed; dpl_cull_native_one = (uint32_t)v; }
extern int dpl_up_defer __attribute__((weak));   /* dpl_render_vgl.c (r241): user-pointer draws' inputs on the render thread */
static int have_updefer(void) { return &dpl_up_defer != NULL; }
static void ap_updefer(int v, int changed) { (void)changed; dpl_up_defer = v; }
extern uint32_t dpl_radd_split __attribute__((weak));   /* recchain 7 (dpl_recchain_hle.c): the record add's timers */
static const char *const k_raddsplit_l[] = { "OFF", "ALL CALLS", "BATCH CULL" };
static int have_raddsplit(void) { return &dpl_radd_split != NULL; }
static void ap_raddsplit(int v, int changed) { (void)changed; dpl_radd_split = (uint32_t)v; }
extern uint32_t dpl_offload_viewswap_test __attribute__((weak));
static int have_viewswap(void) { return &dpl_offload_viewswap_test != NULL; }
static const char *const k_viewswap_l[] = { "OFF", "CAMERA (1)", "VIEW PART (2)", "HEAD (4)", "FOV (8)", "VIEW + HEAD (6)", "ALL (15)" };
static const uint32_t k_viewswap_v[] = { 0, 1, 2, 4, 8, 6, 15 };
static void ap_viewswap(int v, int changed) { (void)changed; dpl_offload_viewswap_test = v >= 0 && v < 7 ? k_viewswap_v[v] : 0u; }
static void env_f4(uint32_t a, float x, float y, float z, float w)
{
    const float f[4] = { x, y, z, w };
    for (unsigned i = 0; i < 4; ++i) { uint32_t u; memcpy(&u, &f[i], 4); X_W32(a + 4u * i) = u; }
}
/* port (12-26) MOVIE LIGHT: the light of the mission movies' daylight scenes (Coney Island): a strong warm sun, a neutral ambient, a pale blue haze that starts later, mixed with
 * the game's own values by its night factor (+0x210, 0 day .. 1 night): at night all is the game's. The game's value is kept apart from ours: one it has not written again is ours of the last frame */
static float movie_mix(uint32_t a, unsigned i, float day, float n, float f)   /* f: NIGHT LIGHT's factor, 1 = none */
{
    static float ours[10], game[10];
    float v; uint32_t u = X_M32(a); memcpy(&v, &u, 4);
    if (v != ours[i]) game[i] = v;
    v = (day + (game[i] - day) * n) * f;
    ours[i] = v; memcpy(&u, &v, 4); X_W32(a) = u;
    return v;
}
/* port (12-26, research/port_look_1226) NIGHT LIGHT: the ambient's and the sun's factor at full night, and how far the picture's middle goes in the frame's last copy. Lamps, windows, headlights and
 * neon have their own light: they stay, and stand out more in a darker night. Both by the game's night factor n: nothing by day, part of it at dusk */
static const float k_night_f[5] = { 0.45f, 0.70f, 1.0f, 1.30f, 1.60f }, k_night_t[5] = { -0.35f, -0.20f, 0.0f, 0.22f, 0.45f };
static float env_night(uint32_t e)               /* the game's night factor, 0 day .. 1 night */
{
    float n; const uint32_t u = X_M32(e + 0x210u); memcpy(&n, &u, 4);
    return n > 0.0f ? n < 1.0f ? n : 1.0f : 0.0f;
}
static void movie_env(uint32_t e, float n, float f, int movie)   /* movie 0: the game's own light, times f */
{
    static const float am[3] = { 0.44f, 0.44f, 0.47f }, su[3] = { 1.02f, 0.89f, 0.73f }, fo[3] = { 0.78f, 0.86f, 0.92f };
    for (unsigned i = 0; i < 3u; ++i) {
        movie_mix(e + 0xA0u + 4u * i, i, am[i], movie ? n : 1.0f, f);
        movie_mix(e + 0xE0u + 4u * i, 3u + i, su[i], movie ? n : 1.0f, f);
        if (movie) movie_mix(e + 0x100u + 4u * i, 6u + i, fo[i], n, 1.0f);   /* the fog stays: the game's night sky does not follow the light either */
    }
    if (!movie) return;
    movie_mix(e + 0xF8u, 9u, 950.0f, n, 1.0f);
    dpl_movie_k = 1.0f - n;
}
/* TIME OF DAY: the manager's clock (found from the vita_2 / 3 / 4 snapshots: +0x110 float seconds of the day - 49450 at
 * 13:44, 50121 at 13:55, 52354 at 14:32 - with +0x108 the hour and +0x10C the minute; game time runs ~11x real time).
 * Held at the chosen hour at every frame start; the next ticks advance it a little and blend the environment from it. */
static int g_tod;                                    /* 0 the game's clock, k = hour 3 * (k - 1) */
static const char *const k_tod_l[] = { "GAME", "00:00", "03:00", "06:00", "09:00", "12:00", "15:00", "18:00", "21:00" };
static void ap_tod(int v, int changed) { (void)changed; g_tod = v; }
/* CHEATS (r211; the coordinator's RE): the progress object P = [0x339B8C] keeps a byte a cheat at P + 0xBAA + id (ids
 * 0..11), bit 0 unlocked (the code entered / the milestone reached), bit 1 active (what Settings -> Cheats flips; the
 * game asks 0x116020 for it). ON sets both bits at every frame start, as the game's own toggle would leave them; OFF
 * after ON clears bit 1 once, and then the game's own setting stands. All weapons (10) also gives the weapons on the
 * next mission start or garage visit, not at once (the code entry's one-off give is not repeated). */
enum { CHEATS_N = 12 };
static int g_cheat_on[CHEATS_N], g_cheat_clear[CHEATS_N], g_any_cheat;
static void cheat_set(int id, int v, int changed)
{
    g_cheat_on[id] = v;
    if (changed && !v) g_cheat_clear[id] = 1;
    g_any_cheat = 0;
    for (int i = 0; i < CHEATS_N; ++i) g_any_cheat |= g_cheat_on[i] | g_cheat_clear[i];
}
#define CHEAT_AP(n, id) static void ap_cheat##n(int v, int changed) { cheat_set(id, v, changed); }
CHEAT_AP(0, 0) CHEAT_AP(1, 1) CHEAT_AP(2, 2) CHEAT_AP(3, 3) CHEAT_AP(4, 4) CHEAT_AP(5, 5)
CHEAT_AP(6, 6) CHEAT_AP(7, 7) CHEAT_AP(8, 8) CHEAT_AP(9, 9) CHEAT_AP(10, 10) CHEAT_AP(11, 11)
static void cheats_frame(void)
{
    const uint32_t P = X_M32(0x339B8Cu);
    if (P < 0x80000000u || P >= 0x84000000u) return;       /* the profile not loaded yet */
    for (int i = 0; i < CHEATS_N; ++i) {
        const uint32_t a = P + 0xBAAu + (uint32_t)i;
        if (g_cheat_on[i]) X_W8(a) = (uint8_t)(X_M8(a) | 3u);
        else if (g_cheat_clear[i]) { X_W8(a) = (uint8_t)(X_M8(a) & ~2u); g_cheat_clear[i] = 0; }
    }
}
/* ERA (r212; the coordinator's dpl_era_switch, decomp/dpl_era_hle.c): the game's own Then / Now switch - the era dword
 * P + 0x13BC (P = [0x339B8C]: 0 Now, 1 Then), the checkpoint copies and the event "levelswitch_<era>", whose world swap
 * runs in the next frames as in the game. The row asks; the switch runs at the next frame start (dpl_menu_frame_ctx,
 * from dpl_offload_frame_start: the game thread, before the frame, outside the traversal), so after the menu is
 * closed, and only in gameplay (state 0x93); R482: with the game's pause menu open it waits for the resume (lvl_change_ok). Not saved in options.txt
 * (it would switch at every boot). dpl_era_save: 1 = the game's own checkpoint call 0xFBE80(1), which may start a
 * memory-card autosave (the story's switch does; the coordinator: try it if the switch hangs). */
extern int dpl_era_switch(xctx *c, int era) __attribute__((weak));
extern void dpl_offload_hold_inline(int frames) __attribute__((weak));   /* dpl_offload.c: passes on core 0 for a level change */
extern int dpl_era_save __attribute__((weak));
extern uint32_t dpl_era_switches __attribute__((weak));
static int g_era_req = -1;                        /* -1 none, else the era asked for */
static int have_era(void) { return dpl_era_switch != NULL; }
static void ap_era(int v, int changed) { if (changed && v > 0) g_era_req = v - 1; }
static void ap_erasave(int v, int changed) { (void)changed; if (&dpl_era_save) dpl_era_save = v; }
static int era_state(void)                        /* K_INFO: 0 not in a game yet, 1 Now, 2 Then */
{
    const uint32_t P = X_M32(0x339B8Cu);
    if (P < 0x80000000u || P >= 0x84000000u) return 0;
    const uint32_t e = X_M32(P + 0x13BCu);
    return e == 0u ? 1 : e == 1u ? 2 : 0;
}
static const char *const k_era_now_l[] = { "NOT IN A GAME", "NOW (2006)", "THEN (1978)" };
static const char *const k_era_l[] = { "-", "NOW (2006)", "THEN (1978)" };
/* FREE CAMERA (r213; the coordinator's dpl_freecam, decomp/dpl_freecam_hle.c): the main view's camera setter 0x250230
 * takes dpl_freecam_m instead of the camera director's matrix (rows 0-2 right / up / forward, w 0; row 3 the position,
 * w 1 - the slot object's camera at +0x1E0). Turned on from the menu only (SELECT is half of the menu's chord): the
 * camera starts where the game's is (view 3's slot object = [0x39FC78 + 12] - 0x80) once in gameplay, then flies from
 * the pad while the game gets a neutral pad (dpl_menu_pad): left stick forward / back / sideways, right stick look,
 * R up, L down, SQUARE held 5x faster. Yaw turns about the world's up (+y) toward the camera's right row, pitch turns
 * the forward row toward the up row; both senses come from the rows themselves, so the game's handedness doesn't
 * matter (LOOK: INVERTED if up / down feel wrong). The streaming keeps following the car. Not saved. */
extern int dpl_freecam __attribute__((weak));
extern int dpl_freecam_view __attribute__((weak));
extern float dpl_freecam_m[16] __attribute__((weak));
extern uint32_t dpl_freecam_uses __attribute__((weak));
static int g_fc_want, g_fc_invert = 2;           /* g_fc_invert: the CONTROLS row (0 normal, 1 inverted, 2 modern = its default) */
static uint64_t g_fc_t;
static int have_freecam(void) { return &dpl_freecam != NULL && &dpl_freecam_m != NULL && &dpl_freecam_view != NULL; }
static void ap_freecam(int v, int changed) { (void)changed; g_fc_want = v; }
static void ap_fclook(int v, int changed) { (void)changed; g_fc_invert = v; }
static const char *const k_fclook_l[] = { "NORMAL", "INVERTED", "MODERN" };
static float fc_dot(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static void fc_norm(float *a) { const float l = sqrtf(fc_dot(a, a)); if (l > 1e-6f) { a[0] /= l; a[1] /= l; a[2] /= l; } }
static float fc_axis(int v)                       /* a stick 0..255 -> -1..1 with a dead zone */
{
    float x = ((float)v - 128.0f) / 127.0f;
    if (x > 1.0f) x = 1.0f;
    if (x < -1.0f) x = -1.0f;
    if (fabsf(x) < 0.2f) return 0.0f;
    return (x - (x > 0.0f ? 0.2f : -0.2f)) / 0.8f;
}
static void freecam_frame(void)
{
    if (!have_freecam()) return;
    const uint64_t now = sceKernelGetProcessTimeWide();
    float dt = g_fc_t ? (float)(now - g_fc_t) / 1e6f : 0.0f;
    g_fc_t = now;
    if (dt > 0.25f) dt = 0.25f;                   /* at a few fps: steps of a quarter second at most */
    if (!g_fc_want) {
        if (dpl_freecam) { dpl_freecam = 0; MLOG("free camera off (%u setter calls given it)\n", &dpl_freecam_uses ? dpl_freecam_uses : 0u); }
        return;
    }
    float *m = dpl_freecam_m, *r = m, *u = m + 4, *f = m + 8, *pos = m + 12;
    if (!dpl_freecam) {                           /* start from the game's camera, once in gameplay */
        if (dpl_render_get(DPL_RS_STATE) != 0x93) return;
        const int vw = dpl_freecam_view >= 0 && dpl_freecam_view < 16 ? dpl_freecam_view : 3;
        const uint32_t view = X_M32(0x39FC78u + 4u * (uint32_t)vw);
        if (view < 0x10080u || view >= 0x84000000u) return;
        const uint32_t cam = view - 0x80u + 0x1E0u;
        for (unsigned i = 0; i < 16u; ++i) { const uint32_t w = X_M32(cam + 4u * i); memcpy(&m[i], &w, 4); }
        dpl_freecam = 1;
        MLOG("free camera on: view %d (slot object %08X) at %.1f %.1f %.1f, forward %.2f %.2f %.2f\n", vw, view - 0x80u,
             (double)pos[0], (double)pos[1], (double)pos[2], (double)f[0], (double)f[1], (double)f[2]);
        return;
    }
    SceCtrlData p;
    if (sceCtrlPeekBufferPositiveExt2(0, &p, 1) < 0) return;
    /* MODERN (r215, the user's spec: right stick left / right looks left / right, left stick up / down forward / back,
     * left / right sideways): the camera looks along -row 2 - the game's rows are an OpenGL-style camera (right, up,
     * BACK): in NORMAL, looking left / right and forward / back came out reversed and up / down needed INVERTED */
    const int modern = g_fc_invert == 2;
    const float fw[3] = { modern ? -f[0] : f[0], modern ? -f[1] : f[1], modern ? -f[2] : f[2] };   /* where it looks */
    const float yaw = fc_axis(p.rx) * 1.6f * dt;  /* stick right: turn right */
    float pitch = -fc_axis(p.ry) * 1.2f * dt;     /* stick up (ry < 128): look up */
    if (g_fc_invert) pitch = -pitch;              /* INVERTED; MODERN too (row 2 toward up is looking down there) */
    if (yaw != 0.0f) {                            /* about the world's up; the sense that brings the view toward right */
        const float s = (fw[2] * r[0] - fw[0] * r[2]) >= 0.0f ? yaw : -yaw, cs = cosf(s), sn = sinf(s);
        float *rows[3] = { r, u, f };
        for (unsigned k = 0; k < 3u; ++k) {
            float *v = rows[k];
            const float x = v[0], z = v[2];
            v[0] = x * cs + z * sn; v[2] = -x * sn + z * cs;
        }
    }
    if (pitch != 0.0f) {                          /* forward toward up; not past straight up / down */
        const float cs = cosf(pitch), sn = sinf(pitch);
        float nf[3], nu[3];
        for (unsigned k = 0; k < 3u; ++k) { nf[k] = f[k] * cs + u[k] * sn; nu[k] = u[k] * cs - f[k] * sn; }
        if (fabsf(nf[1]) < 0.985f || fabsf(nf[1]) < fabsf(f[1])) { memcpy(f, nf, sizeof nf); memcpy(u, nu, sizeof nu); }
    }
    fc_norm(f);                                   /* orthonormal again, the up row on the side it was */
    { const float d = fc_dot(r, f); for (unsigned k = 0; k < 3u; ++k) r[k] -= d * f[k]; fc_norm(r); }
    {
        float c3[3] = { f[1] * r[2] - f[2] * r[1], f[2] * r[0] - f[0] * r[2], f[0] * r[1] - f[1] * r[0] };
        if (fc_dot(c3, u) < 0.0f) { c3[0] = -c3[0]; c3[1] = -c3[1]; c3[2] = -c3[2]; }
        memcpy(u, c3, sizeof c3);
    }
    r[3] = u[3] = f[3] = 0.0f; pos[3] = 1.0f;
    const float speed = (p.buttons & SCE_CTRL_SQUARE) ? 60.0f : 12.0f;   /* units a second (about metres) */
    const float mf = -fc_axis(p.ly), ms = fc_axis(p.lx);
    const float mu = ((p.buttons & SCE_CTRL_R1) ? 1.0f : 0.0f) - ((p.buttons & SCE_CTRL_L1) ? 1.0f : 0.0f);
    for (unsigned k = 0; k < 3u; ++k) pos[k] += ((modern ? -f[k] : f[k]) * mf + r[k] * ms) * speed * dt;
    pos[1] += mu * speed * dt;
}
/* DEV TOOLS (r221; the dev-tools session's decomp/dpl_spawn_hle.c and dpl_mission_hle.c, through the coordinator): run
 * like the era switch at the next frame start (dpl_menu_frame_ctx), in gameplay only (state 0x93), else dropped and
 * logged. SPAWN CAR: a car of that type 18 m in front of the camera (the free camera's when it is on); a model that is
 * not resident streams in first (dpl_spawn_ahead answers 0: asked again each frame, up to 200 frames). REMOVE SPAWNED
 * CAR: the last one made (never the car the player is in). START CAR: the player's car at the next level load (-: the
 * script's own). MISSION JUMP (TEST - not yet run on a Vita): the level's earlier missions marked complete, then the
 * switch to its era; save first. The rows go back to - after their action and are not saved. */
extern int dpl_spawn_ahead(xctx *c, uint32_t model, float dist) __attribute__((weak));
extern int dpl_despawn_vehicle(xctx *c, uint32_t car) __attribute__((weak));
extern uint32_t dpl_spawn_last __attribute__((weak));
extern int dpl_start_vehicle(xctx *c, int model) __attribute__((weak));
extern int dpl_mission_jump(xctx *c, int level) __attribute__((weak));
extern const char *dpl_level_name(int level) __attribute__((weak));
static void opt_reset(const char *key);           /* below the table: the row back to its default */
static void opt_set_max(const char *key, int max);   /* below the table: a K_CHOICE row's last value (runtime labels) */
static const char *const k_car_l[] = { "-",
    "ALBION", "ALBION RACER", "ANTILLI VO3", "ATLUS", "ATLUS RACER", "CHALLENGER", "CHALLENGER CARGO TRLR",
    "CHALLENGER FLATBED TRLR", "CHALLENGER TANKER TRLR", "COLONNA", "COLONNA RACER", "ENFORCER", "HOTROD", "INDIANA",
    "KRAMER", "KRAMER RACER", "MIYAGI", "MONTARA", "MUTSUMI 1000R", "MX2000", "MX2000 RACER", "NEGOTIATOR", "NOMAD",
    "NOMAD RACER", "OLYMPIC", "PARAMEDIC", "PRESTIGE", "PRESTIGE RACER", "SAFARI", "SCHWEIZER", "SCHWEIZER RACER",
    "SECURITY VAN", "TERAMO", "TERAMO RACER", "ZENDA", "ZENDA RACER", "ARDENNE", "ARDENNE RACER", "BONSAI",
    "BONSAI RACER", "BROOKLYN", "BROOKLYN RACER", "BUS", "CHAUFFEUR", "CHOPPER", "CITATION", "COURIER", "COYOTE",
    "COYOTE RACER", "DELIVERY VAN", "DOLVA", "DOLVA FLATBED", "DOZER", "EAGLE", "EAGLE RACER", "EUROTECH LIFTER",
    "FAIRVIEW", "FIRETRUCK", "GRAND VALLEY", "KENILWORTH", "LAND ROAMER", "MEAT WAGON", "MELIZZANO",
    "MELIZZANO RACER", "RAVEN", "RAVEN RACER", "REFUSE TRUCK", "REGINA", "REGINA RACER", "RHAPSODY", "ROSALITA",
    "SAN MARINO", "SAN MARINO RACER", "SAN MARINO SPYDER", "SAN MARINO SPYDER RACER", "SCHOOL BUS", "SOL AIRE",
    "TRAVELLER", "WAYFARER", "WOMBAT", "WOODY", "WRECKER", "YAMASHITA 900", "MISSION TRUCK", "PRISON BUS",
    "RAM RAIDER", "PRISON VAN", "PIMP WAGON", "THE MEXICANS RIDE", "SWIFT VAN", "ANTILLI VO3 SPECIAL",
    "ARDENNE PUNK", "BROOKLYN PUNK", "COYOTE PUNK", "EAGLE PUNK", "OLYMPIC PUNK" };
static const char *const k_despawn_l[] = { "-", "REMOVE LAST" };
static const char *k_jump_l[34];                  /* "-", then levels 6..38 (dpl_level_name, made once) */
static char g_jump_txt[33][24];
static int g_spawn_req = -1, g_spawn_tries, g_despawn_req, g_startcar_req = -2, g_jump_req = -1;
static int g_spawn_hold;   /* R422: frames the pending spawn waited out of gameplay (the game's loading state 0x94) */
extern int dpl_spawn_mission __attribute__((weak));   /* dpl_spawn_hle.c (devtools2): 1 a mission's vehicle (enterable) */
static int have_spawnmission(void) { return &dpl_spawn_mission != NULL; }
static void ap_spawnmission(int v, int changed) { (void)changed; dpl_spawn_mission = v; }
/* dev tools' enterability revision (r245, dpl_spawn_hle.c d97ad64d): both on by default, toggles for an A/B */
extern int dpl_enter_log __attribute__((weak));   /* dev tools (r256, dpl_enterlog_split_hle.c): the enter attempts logged */
static int have_enterlog(void) { return &dpl_enter_log != NULL; }
static void ap_enterlog(int v, int changed) { (void)changed; dpl_enter_log = v; if (v && &dpl_enterlog_sites) dpl_enterlog_sites = 1; }   /* M6 (11-29): its counts (DECOMP TIMERS keeps them on while ENTER LOG is) */
extern int dpl_spawn_ground_ray __attribute__((weak));          /* the spawn point dropped to the ground under the camera */
extern uint32_t dpl_spawn_actor_setup __attribute__((weak));    /* mission way: the vehicle actor's setter calls */
extern float dpl_spawn_ground_y __attribute__((weak));          /* the last spawn height (for the log) */
static int have_spawnground(void) { return &dpl_spawn_ground_ray != NULL; }
static void ap_spawnground(int v, int changed) { (void)changed; dpl_spawn_ground_ray = v; }
static int have_spawnactor(void) { return &dpl_spawn_actor_setup != NULL; }
static void ap_spawnactor(int v, int changed) { (void)changed; dpl_spawn_actor_setup = (uint32_t)v; }
/* r277 (dev-tools enter2, dpl_spawn_hle.c): after the spawn the vehicle actor's 0xD0620 puts the car in the enterable
 * list [0x339BB0] that Triangle's finder 0xB4270 searches (uint32_t dpl_spawn_enterable = 1; 0 = r265's spawn);
 * dpl_spawn_listed: 1 when the spawned car is in that list */
extern uint32_t dpl_spawn_enterable __attribute__((weak));
extern uint32_t dpl_spawn_listed __attribute__((weak));
static int have_spawnenter(void) { return &dpl_spawn_enterable != NULL; }
static void ap_spawnenter(int v, int changed) { (void)changed; dpl_spawn_enterable = (uint32_t)v; }
/* r277 (material box): 0x99370's box test as native C (int dpl_box99370_native = 1; 0 = ssa.py's arm) */
extern int dpl_box99370_native __attribute__((weak));
static int have_box99370(void) { return &dpl_box99370_native != NULL; }
static void ap_box99370(int v, int changed) { (void)changed; dpl_box99370_native = v != 0; }
static int have_spawn(void) { return dpl_spawn_ahead != NULL && dpl_despawn_vehicle != NULL && &dpl_spawn_last != NULL; }
/* CHARACTER (r234; the dev-tools session's decomp/dpl_character_hle.c): the player's character model. At once when the
 * player is on foot and the model is in (the game's own despawn / spawn of the player at the same spot), else pending
 * until then (dpl_character_pump, every frame start in gameplay); kept for every later level load either way (the
 * developers' override the level set-up reads). DEFAULT: the era's own. CHARACTER AT ONCE off: the next load only.
 * The labels are the models' source names (dpl_character_name), made once; an id without a model is left out. */
extern int dpl_character_set(xctx *c, uint32_t id) __attribute__((weak));
extern int dpl_character_pump(xctx *c) __attribute__((weak));
extern int dpl_character_count(void) __attribute__((weak));
extern const char *dpl_character_name(uint32_t id) __attribute__((weak));
extern int dpl_char_now __attribute__((weak));
enum { CHAR_ROWS = 182 };                         /* "-", DEFAULT, then up to 180 named models */
static const char *k_char_l[CHAR_ROWS];
static uint16_t g_char_id[CHAR_ROWS];             /* label -> id (0 DEFAULT; 0xFFFF a filler, no action) */
static char g_char_txt[CHAR_ROWS - 2][24];
static int g_char_req = -1;
static int have_character(void)
{
    if (!dpl_character_set || !dpl_character_pump || !dpl_character_count || !dpl_character_name) return 0;
    if (!k_char_l[0]) {
        k_char_l[0] = "-"; g_char_id[0] = 0xFFFFu;
        k_char_l[1] = "DEFAULT"; g_char_id[1] = 0;
        unsigned n = 2;
        for (int id = 1, cnt = dpl_character_count(); id < cnt && n < CHAR_ROWS; ++id) {
            const char *s = dpl_character_name((uint32_t)id);
            if (!s) continue;
            char *t = g_char_txt[n - 2];
            int k = 0;
            for (; s[k] && k < 23; ++k) { const char ch = s[k]; t[k] = (ch == '_' || ch == '/') ? ' ' : (ch >= 'a' && ch <= 'z') ? (char)(ch - 32) : ch; }
            t[k] = 0;
            k_char_l[n] = t; g_char_id[n] = (uint16_t)id; ++n;
        }
        opt_set_max("character", (int)n - 1);     /* the row ends at the last name */
        for (; n < CHAR_ROWS; ++n) { k_char_l[n] = "-"; g_char_id[n] = 0xFFFFu; }
    }
    return 1;
}
static int have_charnow(void) { return have_character() && &dpl_char_now != NULL; }
static void ap_character(int v, int changed) { if (changed && v > 0) g_char_req = v; }
static void ap_charnow(int v, int changed) { (void)changed; dpl_char_now = v; }
static int have_startcar(void) { return dpl_start_vehicle != NULL; }
static int have_mission(void)
{
    if (!dpl_mission_jump || !dpl_level_name) return 0;
    if (!k_jump_l[0]) {
        k_jump_l[0] = "-";
        for (int i = 0; i < 33; ++i) {                /* the font: capitals, no '/' */
            const char *n = dpl_level_name(6 + i);
            int k = 0;
            for (; n && n[k] && k < 23; ++k) { char ch = n[k]; g_jump_txt[i][k] = ch == '/' ? ' ' : (ch >= 'a' && ch <= 'z') ? (char)(ch - 32) : ch; }
            g_jump_txt[i][k] = 0;
            k_jump_l[1 + i] = g_jump_txt[i];
        }
    }
    return 1;
}
static void ap_spawn(int v, int changed) { if (changed && v > 0) { g_spawn_req = v - 1; g_spawn_tries = 0; g_spawn_hold = 0; } }
static void ap_despawn(int v, int changed) { if (changed && v > 0) g_despawn_req = 1; }
/* r318 (dev tools warp, decomp dpl_warp_hle.c): PLAYER TO CAMERA - in FREE CAMERA, the player's car (or the player on
 * foot) to 5 m in front of the camera, facing the way it looks; free camera off afterwards */
extern int dpl_player_warp(xctx *c, const float pos[3], float heading) __attribute__((weak));
extern int dpl_warp_last __attribute__((weak));
extern float dpl_warp_y __attribute__((weak));
static const char *const k_warp_l[] = { "-", "GO" };
static int g_warp_req;
static int have_warp(void) { return dpl_player_warp != NULL && have_freecam(); }
static void ap_warp(int v, int changed) { if (changed && v > 0) g_warp_req = 1; }
static void ap_startcar(int v, int changed) { if (changed) g_startcar_req = v - 1; }   /* -1: the script's own */
static void ap_jump(int v, int changed) { if (changed && v > 0) g_jump_req = 5 + v; }  /* 1 = level 6 */
extern void dpl_par_selftest(xctx *c) __attribute__((weak));
static int g_dt_selftest_done;                   /* (B3: dpl_menu_frame_calls_game reads it) */
/* R482 (port, 12-23, ADD96 BA402): A LEVEL CHANGE (SWITCH ERA, MISSION JUMP) WAITS FOR THE GAME'S PAUSE MENU. Sent with that
 * menu open the game froze (R481, 12-23): GAME EXIT 0xA4100 takes the menu apart and then draws view 1 through it; the game's
 * own switch closes its menu first (0xA39F5 / 0xA3A21 call 0x9FDA0). So: held while the menu is open - [0x328854], or
 * [[0x339B54] + 0x4C], the renderer's own test - and until 8 game ticks ([[0x33999C] + 4], counted by 0x134E50) have run
 * since it was last seen open. 1 send now, 0 wait, -1 give up (600 frame starts, no menu, not in play). No call into the game. */
static const char *g_lvl_note;                   /* on screen while held (the frame-rate line), else NULL */
static int lvl_change_ok(int *held, const char *note, int st)
{
    static uint32_t tick0;
    static int idle;
    const uint32_t s = X_M32(0x339B54u), o = X_M32(0x33999Cu);
    const int open = X_M8(0x328854u) != 0 || (s >= 0x10000u && s < 0x84000000u && X_M8(s + 0x4Cu) != 0);
    const uint32_t tick = o >= 0x10000u && o < 0x84000000u ? X_M32(o + 4u) : 0u;
    if (!*held || open || st != 0x93) tick0 = tick;
    if (!*held || open) idle = 0;
    if (open && *held < 2) MLOG("%s (the game's pause menu is open)\n", note);
    *held = open ? 2 : *held ? *held : 1;
    g_lvl_note = open ? note : NULL;
    if (tick - tick0 >= 8u) { *held = 0; return 1; }     /* never with the menu open or out of play: tick0 follows tick there */
    if (++idle > 600) { *held = 0; return -1; }
    return 0;
}
static void devtools_frame(xctx *c)
{
    const int st = dpl_render_get(DPL_RS_STATE), game = st == 0x93;
    {   /* r284: dpl_par's typed parts checked once on the device, at the first gameplay frame (dpl_par.c) */
        if (game && !g_dt_selftest_done && dpl_par_selftest) { g_dt_selftest_done = 1; dpl_par_selftest(c); }
        extern void dpl_vmprof_boot(void) __attribute__((weak));   /* r290: the VM profiler's sampler, idle until asked */
        static int vm_done;
        if (game && !vm_done && dpl_vmprof_boot) { vm_done = 1; dpl_vmprof_boot(); }
    }
    if (g_spawn_req >= 0 && have_spawn()) {
        const int m = g_spawn_req;
        if (!game && st != 0x94 && g_spawn_tries == 0) {
            MLOG("spawn %s dropped: not in gameplay (state %d)\n", k_car_l[1 + m], st); g_spawn_req = -1; opt_reset("spawn");
        } else if (!game) {   /* R422 (the user 11-11: no spawn since r393): the model streaming in puts the game in state
                               * 0x94 (the disk icon) for a frame, and that frame dropped the started request. Wait it out:
                               * no call, no try counted; 600 frames out of gameplay drop it */
            if (++g_spawn_hold == 1) MLOG("spawn %s waits: game state %02X (loading)\n", k_car_l[1 + m], st & 0xFF);
            if (g_spawn_hold > 600) {
                MLOG("spawn %s dropped: %d frames out of gameplay (state %d)\n", k_car_l[1 + m], g_spawn_hold, st);
                g_spawn_req = -1; opt_reset("spawn");
            }
        } else {
            const int r = dpl_spawn_ahead(c, (uint32_t)m, 18.0f);
            if (r != 0 || ++g_spawn_tries > 200) {
                MLOG("spawn %s (model %d): %s, car %08X (mission way %d, on ground %d at y %.2f, actor setup %u, enterable %u, "
                     "listed %u; %d frames waited out of gameplay)\n",
                     k_car_l[1 + m], m, r > 0 ? "made" : r < 0 ? "refused" : "gave up (the model did not stream in)",
                     r > 0 ? dpl_spawn_last : 0u, &dpl_spawn_mission ? dpl_spawn_mission : -1,
                     &dpl_spawn_ground_ray ? dpl_spawn_ground_ray : -1, &dpl_spawn_ground_y ? (double)dpl_spawn_ground_y : 0.0,
                     &dpl_spawn_actor_setup ? dpl_spawn_actor_setup : 9u, &dpl_spawn_enterable ? dpl_spawn_enterable : 9u,
                     &dpl_spawn_listed ? dpl_spawn_listed : 9u, g_spawn_hold);
                g_spawn_req = -1; opt_reset("spawn");
            }
        }
    }
    if (g_warp_req) {
        g_warp_req = 0; opt_reset("warp");
        if (!game) MLOG("player to camera: not in gameplay (state %d)\n", st);
        else if (!dpl_freecam) MLOG("player to camera: turn FREE CAMERA on first\n");
        else {
            const float *f = dpl_freecam_m + 8, *p = dpl_freecam_m + 12;   /* row 2 forward, row 3 position */
            const float pos[3] = { p[0] + 5.0f * f[0], p[1] + 5.0f * f[1], p[2] + 5.0f * f[2] };
            const float heading = atan2f(f[0], f[2]);
            const int r = dpl_player_warp(c, pos, heading);
            MLOG("player to camera (%.1f, %.1f, %.1f): %s (%d), height %.2f\n", (double)pos[0], (double)pos[1], (double)pos[2],
                 r ? "moved" : "refused", &dpl_warp_last ? dpl_warp_last : 0, &dpl_warp_y ? (double)dpl_warp_y : 0.0);
            if (r) { g_fc_want = 0; opt_reset("freecam"); }   /* the game's camera takes the player again */
        }
    }
    if (g_despawn_req) {
        g_despawn_req = 0; opt_reset("despawn");
        if (!game || !dpl_spawn_last) MLOG("remove spawned car: %s\n", !game ? "not in gameplay" : "none made");
        else { const uint32_t car = dpl_spawn_last; const int r = dpl_despawn_vehicle(c, car); MLOG("remove spawned car %08X: %d\n", car, r); }
    }
    if (g_startcar_req != -2 && have_startcar()) {
        const int r = dpl_start_vehicle(c, g_startcar_req);
        MLOG("start car at the next load: %s (%d)\n", g_startcar_req < 0 ? "the script's own" : k_car_l[1 + g_startcar_req], r);
        g_startcar_req = -2;
    }
    if (have_character()) {
        if (g_char_req > 0) {
            const int v = g_char_req;
            g_char_req = -1; opt_reset("character");
            if (g_char_id[v] == 0xFFFFu) {}
            else if (!game) MLOG("character %s dropped: not in gameplay (state %d)\n", k_char_l[v], st);
            else {
                const int r = dpl_character_set(c, g_char_id[v]);
                MLOG("character %s (id %u): %s\n", k_char_l[v], (unsigned)g_char_id[v],
                     r == 2 ? "changed" : r == 1 ? "when on foot / at the next load" : "not available");
            }
        }
        if (game && dpl_character_pump(c)) MLOG("character: the pending change made\n");
    }
    if (g_jump_req >= 0 && have_mission()) {
        const int lv = g_jump_req;
        static int held;
        const int ok = lvl_change_ok(&held, "MISSION JUMP: RESUME THE GAME", st);   /* R482: not with the game's pause menu open */
        if (ok) { g_jump_req = -1; opt_reset("jump"); }
        if (!ok) {}
        else if (ok < 0) MLOG("mission jump to level %d dropped: not in gameplay (state %d)\n", lv, st);
        else { if (dpl_offload_hold_inline) dpl_offload_hold_inline(30); const int r = dpl_mission_jump(c, lv); MLOG("mission jump to level %d (%s): %d\n", lv, dpl_level_name(lv), r); }
    }
}
static int menu_reqs_call_game(void)
{
    return g_era_req >= 0 || g_spawn_req >= 0 || g_despawn_req || g_warp_req || g_startcar_req != -2 ||
           g_jump_req >= 0 || g_char_req >= 0 || g_tickmode_req >= 0;
}
/* B3 (dpl_offload.c's hand-off join): this frame start calls the game - a request above, the character pump's pending
 * swap, or the selftest not run yet ("!done", not "game && !done": DPL_RS_STATE comes from present N-1 or N-2) - so
 * region N-1 is joined at the frame start as today */
extern uint32_t dpl_char_pending __attribute__((weak));   /* decomp dpl_character_hle.c */
/* port R432 (B3 review): SORT ON DRAW CORE changed at the last present (ap_sortregion): the next frame start joins region
 * N-1 as today, so core 0's sort never runs beside region N-1's on the one sn_buf; cleared by dpl_menu_frame_ctx below,
 * which runs after dpl_offload_frame_start's B3 decision */
static int g_sortrg_flip;
int dpl_menu_frame_calls_game(void)
{
    return menu_reqs_call_game() || (&dpl_char_pending && dpl_char_pending) || (dpl_par_selftest && !g_dt_selftest_done) ||
           g_sortrg_flip;
}
void dpl_menu_frame_ctx(xctx *c)
{
    g_sortrg_flip = 0;                           /* port R432: this frame start's B3 decision has read it */
    {   /* r311: a request that calls the game (era, spawn, mission jump, character, tick mode): M7's AI job joined first */
        extern void dpl_m7_port_sync(void) __attribute__((weak));
        extern void dpl_tick2w_port_sync(void) __attribute__((weak));   /* r331 (recchain tick2w): the physics job's */
        const int calls_game = menu_reqs_call_game();
        if (dpl_m7_port_sync && calls_game) dpl_m7_port_sync();
        if (dpl_tick2w_port_sync && calls_game) dpl_tick2w_port_sync();
        extern void dpl_vehjob_late_sync(xctx *restrict c) __attribute__((weak));   /* P2 (11-05): VEHICLE JOB LATE JOIN's */
        if (dpl_vehjob_late_sync && calls_game) dpl_vehjob_late_sync(c);
    }
    tickmode_frame(c);
    freecam_frame();
    devtools_frame(c);
    if (g_era_req < 0 || !dpl_era_switch) return;
    const int era = g_era_req;
    static int held;
    const int st = dpl_render_get(DPL_RS_STATE);
    const int ok = lvl_change_ok(&held, "SWITCH ERA: RESUME THE GAME", st);   /* R482: not with the game's pause menu open */
    if (!ok) return;
    g_era_req = -1;
    if (ok < 0) { MLOG("era switch to %s dropped: not in gameplay (state %d)\n", era ? "THEN" : "NOW", st); return; }
    if (dpl_offload_hold_inline) dpl_offload_hold_inline(30);   /* the unload must not race the draw passes (dpl_offload.c) */
    const int r = dpl_era_switch(c, era);
    MLOG("era switch to %s (%s): %s, %u switches so far\n", era ? "THEN" : "NOW",
         &dpl_era_save && dpl_era_save ? "the game's checkpoint and autosave" : "no save",
         r ? "sent" : "not ready (the progress / flow objects are not set up)", &dpl_era_switches ? dpl_era_switches : 0u);
}
static void shadows_frame(void);
static void rain_follow(void);              /* gxm97: below, before shadows_frame */
static void entpar_log(const char *line);   /* r304: below, with the ENTITY PAR row */
static int fixdt_refuse(void);              /* R443 (port, 11-15): FIXED DT: below, with opts_apply */
static void matdefer_refuse(void);          /* R450 (port, 11-17): MATRICES ON RENDER THREAD: below, with fixdt_refuse */
void dpl_menu_frame_start(void)
{
    {   extern void dpl_hitch_frame(void) __attribute__((weak));   /* R443 (port, 11-15): HITCH LOG's record of the frame (dpl_hitch.c), first; off: a call, the switch's load */
        if (dpl_hitch_frame) dpl_hitch_frame(); }
    {   /* R443 (port, 11-15): PAD RECORD / PAD REPLAY's frame index (vita/xk_os_vita_dpl.c dpl_pad_frame), one add a frame */
        extern void dpl_pad_frame_start(void) __attribute__((weak));
        if (dpl_pad_frame_start) dpl_pad_frame_start();
    }
    {   /* R444 (port, 11-16): TEST SPIN's arm, once a frame, and its 5 s line while on (vita/xk_os_vita_dpl.c) */
        extern void dpl_test_spin_frame(void) __attribute__((weak));
        if (dpl_test_spin_frame) dpl_test_spin_frame();
    }
    fixdt_refuse();                                  /* R443 (port, 11-15): FIXED DT: the clock came on with a timing row on: off at the next opts_apply */
    matdefer_refuse();                               /* R450 (port, 11-17): vscdelta off or DRAW MERGE on (an rtrig change too): off at the next opts_apply */
    rain_follow();                                   /* gxm97: RAIN began or ended */
    shadows_frame();                                 /* r272: SHADOWS OFF / BLOB ONLY held each frame */
    { extern void dpl_cow_bench_poll(void) __attribute__((weak));   /* r285: the M3 bench (COW BENCH), XV_COW_CHECK builds */
      if (dpl_cow_bench_poll) dpl_cow_bench_poll(); }
    { extern void dpl_jobs_poll(void) __attribute__((weak));   /* r338 (dpl_jobs.c): JOB BENCH, the priority rows */
      if (dpl_jobs_poll) dpl_jobs_poll(); }
    { extern void dpl_mix_poll(void) __attribute__((weak));   /* r413 (port, vita/xk_os_vita_dpl.c): MIXER CORE's move, its 5 s [audio] mixer line */
      if (dpl_mix_poll) dpl_mix_poll(); }
    {   /* R414 (coordinator 11-10): the mixer on the vehicle job's core (VEHICLE JOB WORKER 0 = core 3, 1 = core 1), once per change */
        extern int dpl_mix_core __attribute__((weak)), dpl_veh_job __attribute__((weak)), dpl_vehjob_worker __attribute__((weak));
        static int last = -2;
        const int job_core = (&dpl_veh_job && dpl_veh_job && &dpl_vehjob_worker) ? (dpl_vehjob_worker ? 1 : 3) : -1;
        const int share = (&dpl_mix_core && job_core >= 0 && dpl_mix_core == job_core) ? job_core : -1;
        if (share != last) {
            if (share >= 0) xk_os_log("[audio] mixer shares core %d with VEHICLE JOB WORKER %d (MIXER CORE moves it)\n", share, dpl_vehjob_worker);
            last = share;
        }
    }
    if (g_any_cheat) cheats_frame();
    {   /* P2 (10-30): WORLD BD210 TIMING - the world update's call 0xBD210 (dpl_lod_bd210_hle.c; its 0x1EB2B0 / 0x1EB330
         * calls included), ms a frame, from the typed rows (WORLD BD210 TYPED on) or the verbatim copies (off:
         * dpl_lod_bd210c_hle.c), every 5 s */
        extern uint32_t dpl_bd210_timing __attribute__((weak));
        extern int dpl_bd210_typed __attribute__((weak));
        extern uint64_t dpl_bd210_typed_us[3] __attribute__((weak));
        extern uint64_t dpl_bd_bd210_total_us __attribute__((weak));
        extern uint32_t dpl_bd210_typed_n[3] __attribute__((weak));   /* R446: the typed rows' calls (BD210, 1EB2B0, 1EB330), with timing on */
        extern uint32_t dpl_bd_bd210_calls __attribute__((weak)), dpl_bd_1eb2b0_calls __attribute__((weak)), dpl_bd_1eb330_calls __attribute__((weak));
        static uint64_t next_us, u0;
        static uint32_t frames, f_last, tn0[3], cn0[3];
        ++frames;
        if (&dpl_bd210_timing && &dpl_bd210_typed && dpl_bd210_typed_us && &dpl_bd_bd210_total_us) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint64_t u = dpl_bd210_typed_us[0] + dpl_bd_bd210_total_us;
                const double nf = (double)(frames - f_last ? frames - f_last : 1);
                {   /* R446: the calls in 5 s, typed rows vs the copies (proof of which body ran) */
                    const uint32_t tn[3] = { dpl_bd210_typed_n ? dpl_bd210_typed_n[0] : 0u, dpl_bd210_typed_n ? dpl_bd210_typed_n[1] : 0u,
                                             dpl_bd210_typed_n ? dpl_bd210_typed_n[2] : 0u };
                    const uint32_t cn[3] = { &dpl_bd_bd210_calls ? dpl_bd_bd210_calls : 0u, &dpl_bd_1eb2b0_calls ? dpl_bd_1eb2b0_calls : 0u,
                                             &dpl_bd_1eb330_calls ? dpl_bd_1eb330_calls : 0u };
                    if (next_us && dpl_bd210_timing)
                        xk_os_log("[world bd210] typed %s, ms a frame: BD210 %.3f (its methods included); calls in 5 s, typed BD210 / 1EB2B0 / 1EB330 "
                                  "%u / %u / %u, copies %u / %u / %u\n", dpl_bd210_typed ? "on" : "off", (double)(u - u0) / nf / 1000.0,
                                  tn[0] - tn0[0], tn[1] - tn0[1], tn[2] - tn0[2], cn[0] - cn0[0], cn[1] - cn0[1], cn[2] - cn0[2]);
                    for (unsigned k = 0; k < 3; ++k) { tn0[k] = tn[k]; cn0[k] = cn[k]; }
                }
                u0 = u;
                f_last = frames;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* P2 (10-30): VTABLE E9EB0 TIMING - the virtual methods 0xE9EB0 and 0xD16D0 (dpl_lod_e9_hle.c), ms a frame each,
         * from the typed rows (VTABLE E9EB0 TYPED on) or the verbatim copies (off: dpl_lod_e9c_hle.c; 0xE9EB0's time
         * includes its 0xD16D0 calls), every 5 s */
        extern uint32_t dpl_e9_timing __attribute__((weak));
        extern int dpl_e9_typed __attribute__((weak));
        extern uint64_t dpl_e9_typed_us[2] __attribute__((weak));
        extern uint64_t dpl_e9_e9eb0_total_us __attribute__((weak)), dpl_e9_d16d0_total_us __attribute__((weak));
        static uint64_t next_us, a0, b0;
        static uint32_t frames, f_last;
        ++frames;
        if (&dpl_e9_timing && &dpl_e9_typed && dpl_e9_typed_us && &dpl_e9_e9eb0_total_us && &dpl_e9_d16d0_total_us) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint64_t a = dpl_e9_typed_us[0] + dpl_e9_e9eb0_total_us, b = dpl_e9_typed_us[1] + dpl_e9_d16d0_total_us;
                const double nf = (double)(frames - f_last ? frames - f_last : 1);
                if (next_us && dpl_e9_timing)
                    xk_os_log("[vtable e9eb0] typed %s, ms a frame: E9EB0 %.3f (its D16D0 included) / D16D0 %.3f\n",
                              dpl_e9_typed ? "on" : "off", (double)(a - a0) / nf / 1000.0, (double)(b - b0) / nf / 1000.0);
                a0 = a; b0 = b;
                f_last = frames;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* P2 (10-30): TICK SLOT 22 TIMING - the second tick's slot-22 call 0x12FB90 (dpl_lod_g22_hle.c), ms a
         * frame, from the typed row (TICK SLOT 22 TYPED on) or the verbatim copy (off: dpl_lod_g22c_hle.c), every 5 s */
        extern uint32_t dpl_g22_timing __attribute__((weak));
        extern int dpl_g22_typed __attribute__((weak));
        extern uint64_t dpl_g22_typed_us[1] __attribute__((weak));
        extern uint64_t dpl_g22_12fb90_total_us __attribute__((weak));
        extern uint32_t dpl_g22_typed_n[1] __attribute__((weak));   /* R446: the typed row's calls, with timing on */
        extern uint32_t dpl_g22_12fb90_calls __attribute__((weak));  /* R446: the copy's */
        static uint64_t next_us, u0;
        static uint32_t frames, f_last, tn0, cn0;
        ++frames;
        if (&dpl_g22_timing && &dpl_g22_typed && dpl_g22_typed_us && &dpl_g22_12fb90_total_us) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint64_t u = dpl_g22_typed_us[0] + dpl_g22_12fb90_total_us;
                const double nf = (double)(frames - f_last ? frames - f_last : 1);
                {   /* R446: the calls in 5 s, typed row vs the copy (proof of which body ran) */
                    const uint32_t tn = dpl_g22_typed_n ? dpl_g22_typed_n[0] : 0u, cn = &dpl_g22_12fb90_calls ? dpl_g22_12fb90_calls : 0u;
                    if (next_us && dpl_g22_timing)
                        xk_os_log("[tick slot 22] typed %s, ms a frame: 12FB90 %.3f; calls in 5 s, typed %u, copy %u\n", dpl_g22_typed ? "on" : "off",
                                  (double)(u - u0) / nf / 1000.0, tn - tn0, cn - cn0);
                    tn0 = tn; cn0 = cn;
                }
                u0 = u;
                f_last = frames;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* P2 (10-30): CAMERA UPDATE TIMING - the camera update 0x1C7780 (dpl_lod_camupd_hle.c), ms a frame, from the typed
         * row (CAMERA UPDATE TYPED on) or the verbatim copy (off: dpl_lod_camupdc_hle.c), every 5 s; it includes the
         * camera controller 0x1BFDF0 it calls (the [camera] line's) */
        extern uint32_t dpl_camupd_timing __attribute__((weak));
        extern int dpl_camupd_typed __attribute__((weak));
        extern uint64_t dpl_camu_typed_us[1] __attribute__((weak));
        extern uint64_t dpl_camu_c7780_total_us __attribute__((weak));
        static uint64_t next_us, u0;
        static uint32_t frames, f_last;
        ++frames;
        if (&dpl_camupd_timing && &dpl_camupd_typed && dpl_camu_typed_us) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint64_t u = dpl_camu_typed_us[0] + dpl_camu_c7780_total_us;
                const double nf = (double)(frames - f_last ? frames - f_last : 1);
                if (next_us && dpl_camupd_timing)
                    xk_os_log("[camera update] typed %s, ms a frame: 1C7780 %.3f (its 1BFDF0 included)\n",
                              dpl_camupd_typed ? "on" : "off", (double)(u - u0) / nf / 1000.0);
                u0 = u;
                f_last = frames;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* R458 (port, 11-27): SHADOW DISTANCE, what it did in the last 5 s (Material's dpl_shadow_dist_n[6]), printed
         * only when the row held one of 60 / 45 / 30 every frame of the block. At FULL nothing of the rule runs (one load
         * and a branch): no line, but a count that moved in a block FULL throughout is a [fail] (the rule ran with the
         * switch 0). The vehicle job's part mode adds from another core without atomics: the counts are approximate
         * (the coordinator 11-27, Q20 b). */
        extern int dpl_shadow_dist __attribute__((weak));
        extern uint32_t dpl_shadow_dist_n[6] __attribute__((weak));
        static uint64_t next_us; static uint32_t l0[6], frames, f0; static int s0, held;
        static const char *const lab[4] = { "FULL", "60", "45", "30" };   /* = k_sdist_l (declared further down) */
        ++frames;
        if (&dpl_shadow_dist && dpl_shadow_dist_n) {
            const int s = dpl_shadow_dist;
            held &= (s == s0);                   /* the block's value, every frame */
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                uint32_t l[6];
                for (unsigned i = 0; i < 6u; ++i) l[i] = ((const volatile uint32_t *)dpl_shadow_dist_n)[i];
                if (next_us && held && s)
                    xk_os_log("[shadowdist] %s in 5 s (%u frames), counts (approximate): volume records tested %u, "
                              "cut %u (typed row %u); kept: the player's car %u, unsure %u; objects across a page %u\n",
                              lab[s & 3], frames - f0, l[0] - l0[0], l[1] - l0[1], l[4] - l0[4], l[2] - l0[2],
                              l[3] - l0[3], l[5] - l0[5]);
                else if (next_us && held && !s && l[0] != l0[0])
                    xk_os_log("[fail] shadowdist: FULL the whole 5 s, but %u volume records tested (the rule ran "
                              "with the switch 0)\n", l[0] - l0[0]);
                memcpy(l0, l, sizeof l0); f0 = frames; s0 = s; held = 1;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* material (11-05): LINE OF SIGHT EVERY N, what it did in the last 5 s */
        extern int dpl_camlos_every __attribute__((weak));
        extern uint32_t dpl_camlos_every_real __attribute__((weak)), dpl_camlos_every_skip __attribute__((weak)), dpl_camlos_every_walks __attribute__((weak));
        extern uint32_t dpl_camlos_every_other __attribute__((weak)), dpl_camlos_every_part __attribute__((weak));
        extern uint32_t dpl_camlos_every_drop[4] __attribute__((weak));
        static uint64_t next_us; static uint32_t l0[9];
        if (&dpl_camlos_every && dpl_camlos_every) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint32_t l[9] = { dpl_camlos_every_real, dpl_camlos_every_skip, dpl_camlos_every_walks, dpl_camlos_every_drop[0], dpl_camlos_every_drop[1], dpl_camlos_every_drop[2], dpl_camlos_every_drop[3], dpl_camlos_every_other, dpl_camlos_every_part };
                if (next_us)
                    xk_os_log("[camlos] every %d: %u real, %u skipped, %u walks; forced real: %u tick gap, %u object or mode, %u moved, %u age; %u other callers, %u on a part\n",
                              dpl_camlos_every, l[0] - l0[0], l[1] - l0[1], l[2] - l0[2], l[3] - l0[3], l[4] - l0[4], l[5] - l0[5], l[6] - l0[6], l[7] - l0[7], l[8] - l0[8]);
                memcpy(l0, l, sizeof l0);
                next_us = now + 5000000u;
            }
        }
    }
    {   /* P2 (10-30): CAMERA TYPED TIMING - the camera controller 0x1BFDF0 and its line-of-sight walk 0x1BDAE0
         * (dpl_lod_camlos_hle.c), ms a frame each, from the typed rows (CAMERA TYPED on) or the verbatim copies (off:
         * dpl_lod_camlosc_hle.c; 0x1BFDF0's time includes its 0x1BDAE0 calls), every 5 s */
        extern uint32_t dpl_camlos_timing __attribute__((weak));
        extern int dpl_camlos_typed __attribute__((weak));
        extern uint64_t dpl_caml_typed_us[2] __attribute__((weak));
        extern uint64_t dpl_caml_bfdf0_total_us __attribute__((weak)), dpl_caml_bdae0_total_us __attribute__((weak));
        static uint64_t next_us, u0[2];
        static uint32_t frames, f_last;
        ++frames;
        if (&dpl_camlos_timing && &dpl_camlos_typed && dpl_caml_typed_us) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint64_t u[2] = { dpl_caml_typed_us[0] + dpl_caml_bfdf0_total_us, dpl_caml_typed_us[1] + dpl_caml_bdae0_total_us };
                const double nf = (double)(frames - f_last ? frames - f_last : 1);
                if (next_us && dpl_camlos_timing)
                    xk_os_log("[camera] typed %s, ms a frame: 1BFDF0 %.3f (its 1BDAE0 calls included) / 1BDAE0 %.3f\n",
                              dpl_camlos_typed ? "on" : "off", (double)(u[0] - u0[0]) / nf / 1000.0, (double)(u[1] - u0[1]) / nf / 1000.0);
                u0[0] = u[0]; u0[1] = u[1];
                f_last = frames;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* material (10-29): PLAYER TYPED TIMING - the player method 0xF4090's typed rows (dpl_material_player_hle.c) or
         * their verbatim copies (off: dpl_material_playerc_hle.c), ms a frame: the input query 0x1DDB50 (its binding
         * lookup and list walks included), 0x1FD330, 0x1B08C0, 0x1FDCF0; and calls a frame of the leaves, every 5 s */
        extern uint32_t dpl_player_timing __attribute__((weak));
        extern int dpl_player_typed __attribute__((weak));
        extern uint64_t dpl_ply_typed_us[4] __attribute__((weak));
        extern uint32_t dpl_ply_typed_n[8] __attribute__((weak));
        extern uint64_t dpl_ply_1ddb50_total_us __attribute__((weak)), dpl_ply_1fd330_total_us __attribute__((weak)),
                        dpl_ply_1b08c0_total_us __attribute__((weak)), dpl_ply_1fdcf0_total_us __attribute__((weak));
        extern uint32_t dpl_ply_1ddb50_calls __attribute__((weak)), dpl_ply_1dd840_calls __attribute__((weak)),
                        dpl_ply_4b960_calls __attribute__((weak)), dpl_ply_1dd410_calls __attribute__((weak)),
                        dpl_ply_1dd350_calls __attribute__((weak));
        static uint64_t next_us, u0[4];
        static uint32_t frames, f_last, n0[5];
        ++frames;
        if (&dpl_player_timing && &dpl_player_typed && dpl_ply_typed_us && dpl_ply_typed_n) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint64_t u[4] = { dpl_ply_typed_us[0] + dpl_ply_1ddb50_total_us, dpl_ply_typed_us[1] + dpl_ply_1fd330_total_us,
                                        dpl_ply_typed_us[2] + dpl_ply_1b08c0_total_us, dpl_ply_typed_us[3] + dpl_ply_1fdcf0_total_us };
                const uint32_t n[5] = { dpl_ply_typed_n[0] + dpl_ply_1ddb50_calls, dpl_ply_typed_n[1] + dpl_ply_1dd840_calls,
                                        dpl_ply_typed_n[2] + dpl_ply_4b960_calls, dpl_ply_typed_n[3] + dpl_ply_1dd410_calls,
                                        dpl_ply_typed_n[4] + dpl_ply_1dd350_calls };
                const double nf = (double)(frames - f_last ? frames - f_last : 1);
                if (next_us && dpl_player_timing)
                    xk_os_log("[player] typed %s, ms a frame: query 1DDB50 %.3f / 1FD330 %.3f / 1B08C0 %.3f / 1FDCF0 %.3f;"
                              " calls a frame: 1DDB50 %.0f 1DD840 %.0f 4B960 %.0f 1DD410 %.0f 1DD350 %.0f\n",
                              dpl_player_typed ? "on" : "off", (double)(u[0] - u0[0]) / nf / 1000.0, (double)(u[1] - u0[1]) / nf / 1000.0,
                              (double)(u[2] - u0[2]) / nf / 1000.0, (double)(u[3] - u0[3]) / nf / 1000.0,
                              (n[0] - n0[0]) / nf, (n[1] - n0[1]) / nf, (n[2] - n0[2]) / nf, (n[3] - n0[3]) / nf, (n[4] - n0[4]) / nf);
                for (int i = 0; i < 4; ++i) u0[i] = u[i];
                for (int i = 0; i < 5; ++i) n0[i] = n[i];
                f_last = frames;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* material (11-05): FAR COPS SLEEP, what it did in the last 5 s */
        extern int dpl_cops_sleep __attribute__((weak));
        extern uint32_t dpl_copsl_asleep __attribute__((weak)), dpl_copsl_awake __attribute__((weak)), dpl_copsl_car_skips __attribute__((weak));
        extern uint32_t dpl_copsl_crew_skips __attribute__((weak)), dpl_copsl_real __attribute__((weak)), dpl_copsl_sleeps __attribute__((weak));
        extern uint32_t dpl_copsl_wakes[7] __attribute__((weak)), dpl_copsl_longest __attribute__((weak)), dpl_copsl_seen __attribute__((weak));
        static uint64_t next_us; static uint32_t l0[14];
        if (&dpl_cops_sleep && dpl_cops_sleep) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint32_t l[14] = { dpl_copsl_asleep, dpl_copsl_awake, dpl_copsl_car_skips, dpl_copsl_real, dpl_copsl_crew_skips, dpl_copsl_sleeps,
                                         dpl_copsl_wakes[0], dpl_copsl_wakes[1], dpl_copsl_wakes[2], dpl_copsl_wakes[3], dpl_copsl_wakes[4], dpl_copsl_wakes[5],
                                         dpl_copsl_wakes[6], dpl_copsl_seen };
                if (next_us)
                    xk_os_log("[copsleep] unit-ticks asleep %u, awake %u; car updates skipped %u, run asleep %u; crew ticks skipped %u; sleeps %u; "
                              "wakes: near %u, view %u, alert %u, assigned %u, crew %u, script %u, other %u; longest sleep %u ticks; seen in view while asleep %u\n",
                              l[0] - l0[0], l[1] - l0[1], l[2] - l0[2], l[3] - l0[3], l[4] - l0[4], l[5] - l0[5], l[6] - l0[6], l[7] - l0[7], l[8] - l0[8],
                              l[9] - l0[9], l[10] - l0[10], l[11] - l0[11], l[12] - l0[12], dpl_copsl_longest, l[13] - l0[13]);
                memcpy(l0, l, sizeof l0);
                dpl_copsl_longest = 0u;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* P2 (10-30): SKIP PED REFILL AT 0 % - the pedestrian refill 0x4B820's row (dpl_pedfill.c): refills run /
         * spawned something / skipped at maximum 0, and the pedestrians out [[0x3399A0]+0xD0], every 5 s while any refill
         * happened (none at all in normal play once the area is filled) */
        extern int dpl_ped_fill_skip __attribute__((weak));
        extern uint32_t dpl_ped_fill_runs __attribute__((weak)), dpl_ped_fill_spawned __attribute__((weak)),
                        dpl_ped_fill_skips __attribute__((weak));
        static uint64_t next_us;
        static uint32_t r0, p0, s0;
        if (&dpl_ped_fill_skip && &dpl_ped_fill_runs && &dpl_ped_fill_spawned && &dpl_ped_fill_skips) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint32_t r = dpl_ped_fill_runs - r0, p = dpl_ped_fill_spawned - p0, s = dpl_ped_fill_skips - s0;
                if (next_us && (r || s)) {
                    const uint32_t pm = X_M32(0x003399A0u);
                    xk_os_log("[peds] refills in 5 s: %u run (%u spawned), %u skipped at density 0 (skip %s); peds out %u\n",
                              r, p, s, dpl_ped_fill_skip ? "on" : "off", pm ? X_M32(pm + 0xD0u) : 0u);
                }
                r0 = dpl_ped_fill_runs; p0 = dpl_ped_fill_spawned; s0 = dpl_ped_fill_skips;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* recchain (10-29): QUAD VERTS TIMING - the quad-vertex emitter 0x26C6F0's typed row (dpl_rec_quadv_hle.c) or
         * its verbatim copy (off: dpl_rec_quadvc_hle.c): ms a frame and calls a frame, every 5 s */
        extern uint32_t dpl_quadv_timing __attribute__((weak));
        extern int dpl_quadv_typed __attribute__((weak));
        extern uint64_t dpl_qv_typed_us[1] __attribute__((weak));
        extern uint32_t dpl_qv_typed_n[3] __attribute__((weak));
        extern uint64_t dpl_qv_26c6f0_total_us __attribute__((weak));
        extern uint32_t dpl_qv_26c6f0_calls __attribute__((weak));
        static uint64_t next_us, u0;
        static uint32_t frames, f_last, n0, i0[2];
        ++frames;
        if (&dpl_quadv_timing && &dpl_quadv_typed && dpl_qv_typed_us && dpl_qv_typed_n && &dpl_qv_26c6f0_total_us &&
            &dpl_qv_26c6f0_calls) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint64_t u = dpl_qv_typed_us[0] + dpl_qv_26c6f0_total_us;
                const uint32_t n = dpl_qv_typed_n[0] + dpl_qv_26c6f0_calls, i[2] = { dpl_qv_typed_n[1], dpl_qv_typed_n[2] };
                const double nf = (double)(frames - f_last ? frames - f_last : 1);
                if (next_us && dpl_quadv_timing)
                    xk_os_log("[quadv] typed %s: 0x26C6F0 %.3f ms a frame, %.0f calls a frame (typed items: mode 1 %.0f, "
                              "mode 0 %.0f a frame)\n", dpl_quadv_typed ? "on" : "off", (double)(u - u0) / nf / 1000.0,
                              (n - n0) / nf, (i[0] - i0[0]) / nf, (i[1] - i0[1]) / nf);
                u0 = u; n0 = n; i0[0] = i[0]; i0[1] = i[1];
                f_last = frames;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* recchain (10-30): HUD QUADS TIMING - the HUD items' quad build 0x251A80's typed row (dpl_rec_hudq_hle.c) or its
         * verbatim copy (off: dpl_rec_hudqc_hle.c): ms a frame and calls a frame, every 5 s */
        extern uint32_t dpl_hudq_timing __attribute__((weak));
        extern int dpl_hudq_typed __attribute__((weak));
        extern uint64_t dpl_hq_typed_us[1] __attribute__((weak));
        extern uint32_t dpl_hq_typed_n[1] __attribute__((weak));
        extern uint64_t dpl_hq_251a80_total_us __attribute__((weak));
        extern uint32_t dpl_hq_251a80_calls __attribute__((weak));
        static uint64_t next_us, u0;
        static uint32_t frames, f_last, n0;
        ++frames;
        if (&dpl_hudq_timing && &dpl_hudq_typed && dpl_hq_typed_us && dpl_hq_typed_n && &dpl_hq_251a80_total_us &&
            &dpl_hq_251a80_calls) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint64_t u = dpl_hq_typed_us[0] + dpl_hq_251a80_total_us;
                const uint32_t n = dpl_hq_typed_n[0] + dpl_hq_251a80_calls;
                const double nf = (double)(frames - f_last ? frames - f_last : 1);
                if (next_us && dpl_hudq_timing)
                    xk_os_log("[hudq] typed %s: 0x251A80 %.3f ms a frame, %.0f calls a frame\n", dpl_hudq_typed ? "on" : "off",
                              (double)(u - u0) / nf / 1000.0, (n - n0) / nf);
                u0 = u; n0 = n;
                f_last = frames;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* recchain (10-30): OCC INSTANCES TIMING - the render frame's instance loop 0x1E3B60's typed row
         * (dpl_rec_occinst_hle.c) or its verbatim copy (off: dpl_rec_occinstc_hle.c): ms a frame and calls a frame, every 5 s */
        extern uint32_t dpl_occinst_timing __attribute__((weak));
        extern int dpl_occinst_typed __attribute__((weak));
        extern uint64_t dpl_oi_typed_us[1] __attribute__((weak));
        extern uint32_t dpl_oi_typed_n[1] __attribute__((weak));
        extern uint64_t dpl_oi_1e3b60_total_us __attribute__((weak));
        extern uint32_t dpl_oi_1e3b60_calls __attribute__((weak));
        static uint64_t next_us, u0;
        static uint32_t frames, f_last, n0;
        ++frames;
        if (&dpl_occinst_timing && &dpl_occinst_typed && dpl_oi_typed_us && dpl_oi_typed_n && &dpl_oi_1e3b60_total_us &&
            &dpl_oi_1e3b60_calls) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint64_t u = dpl_oi_typed_us[0] + dpl_oi_1e3b60_total_us;
                const uint32_t n = dpl_oi_typed_n[0] + dpl_oi_1e3b60_calls;
                const double nf = (double)(frames - f_last ? frames - f_last : 1);
                if (next_us && dpl_occinst_timing)
                    xk_os_log("[occinst] typed %s: 0x1E3B60 %.3f ms a frame, %.0f calls a frame\n", dpl_occinst_typed ? "on" : "off",
                              (double)(u - u0) / nf / 1000.0, (n - n0) / nf);
                u0 = u; n0 = n;
                f_last = frames;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* P2 (10-30): D7 FAR PEDS THINK LESS - the pedestrian update's calls by band, the far peds' runs and skips, every 5 s */
        extern int dpl_ped_far_rate __attribute__((weak));
        extern uint32_t dpl_ped_far_calls[3] __attribute__((weak));
        extern uint32_t dpl_ped_far_runs __attribute__((weak)), dpl_ped_far_skips __attribute__((weak));
        static uint64_t next_us;
        static uint32_t c0[3], r0, s0, frames, f_last;
        ++frames;
        if (&dpl_ped_far_rate && dpl_ped_far_calls) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const double nf = (double)(frames - f_last ? frames - f_last : 1);
                if (next_us && dpl_ped_far_rate)
                    xk_os_log("[far peds] rate %s, a frame: ped updates near %.1f / 100-200 %.1f / beyond %.1f; far runs %.1f, skipped %.1f\n",
                              dpl_ped_far_rate >= 2 ? "2+4" : "2", (double)(dpl_ped_far_calls[0] - c0[0]) / nf,
                              (double)(dpl_ped_far_calls[1] - c0[1]) / nf, (double)(dpl_ped_far_calls[2] - c0[2]) / nf,
                              (double)(dpl_ped_far_runs - r0) / nf, (double)(dpl_ped_far_skips - s0) / nf);
                c0[0] = dpl_ped_far_calls[0]; c0[1] = dpl_ped_far_calls[1]; c0[2] = dpl_ped_far_calls[2];
                r0 = dpl_ped_far_runs; s0 = dpl_ped_far_skips; f_last = frames;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* P2 (10-30): PEDESTRIANS TYPED - with FAR PEDS TIMING on, the pedestrian update row's time (every path), every 5 s */
        extern int dpl_ped_typed __attribute__((weak)), dpl_ped_far_rate __attribute__((weak));
        extern uint32_t dpl_pedfar_timing __attribute__((weak)), dpl_ped_row_n __attribute__((weak));
        extern uint64_t dpl_ped_row_us __attribute__((weak));
        static uint64_t next_us, u0;
        static uint32_t n0, frames, f_last;
        ++frames;
        if (&dpl_ped_typed && &dpl_pedfar_timing && &dpl_ped_row_us && &dpl_ped_row_n) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const double nf = (double)(frames - f_last ? frames - f_last : 1);
                if (next_us && dpl_pedfar_timing)
                    xk_os_log("[peds] typed %s, far rate %d: pedestrian update %.2f ms a frame (%.1f calls a frame)\n",
                              dpl_ped_typed ? "on" : "off", &dpl_ped_far_rate ? dpl_ped_far_rate : 0,
                              (double)(dpl_ped_row_us - u0) / 1000.0 / nf, (double)(dpl_ped_row_n - n0) / nf);
                u0 = dpl_ped_row_us; n0 = dpl_ped_row_n; f_last = frames;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* material (10-30): LITTER DENSITY / LITTER TIMING - with LITTER TIMING on, the litter slot 0x1AA2D0's ms a frame
         * (its row's own probe, dpl_mat_split on: the default) and the items kept / dropped a frame, every 5 s */
        extern int dpl_litter_density __attribute__((weak));
        extern uint32_t dpl_litter_timing __attribute__((weak)), dpl_litter_kept __attribute__((weak)),
                        dpl_litter_dropped __attribute__((weak)), dpl_tmat_1aa2d0_calls __attribute__((weak));
        extern uint64_t dpl_tmat_1aa2d0_total_us __attribute__((weak));
        static uint64_t next_us, u0;
        static uint32_t k0, d0, n0, frames, f_last;
        ++frames;
        if (&dpl_litter_density && &dpl_litter_timing && &dpl_litter_kept && &dpl_litter_dropped &&
            &dpl_tmat_1aa2d0_total_us && &dpl_tmat_1aa2d0_calls) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const double nf = (double)(frames - f_last ? frames - f_last : 1);
                if (next_us && dpl_litter_timing)
                    xk_os_log("[litter] density %d%%: litter %.3f ms a frame (%.1f calls a frame); items kept %.0f, dropped %.0f a frame\n",
                              100 - 25 * (dpl_litter_density < 0 ? 0 : dpl_litter_density > 3 ? 3 : dpl_litter_density),
                              (double)(dpl_tmat_1aa2d0_total_us - u0) / 1000.0 / nf, (double)(dpl_tmat_1aa2d0_calls - n0) / nf,
                              (double)(dpl_litter_kept - k0) / nf, (double)(dpl_litter_dropped - d0) / nf);
                u0 = dpl_tmat_1aa2d0_total_us; n0 = dpl_tmat_1aa2d0_calls; k0 = dpl_litter_kept; d0 = dpl_litter_dropped;
                f_last = frames;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* M6 (11-11) LITTER VIEW CULL: litter pairs tested / culled a frame, every 5 s while the counters move (both stay 0 while
         * the switch is off). Written on the threads that build records: read relaxed; a 5 s delta, so a torn period is one line */
        extern int dpl_m6_once_cull __attribute__((weak));
        extern uint32_t dpl_m6_once_tested __attribute__((weak)), dpl_m6_once_culled __attribute__((weak));
        static uint64_t next_us;
        static uint32_t t0, c0, frames, f_last;
        ++frames;
        if (&dpl_m6_once_tested && &dpl_m6_once_culled) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint32_t t = __atomic_load_n(&dpl_m6_once_tested, __ATOMIC_RELAXED), cu = __atomic_load_n(&dpl_m6_once_culled, __ATOMIC_RELAXED);
                const double nf = (double)(frames - f_last ? frames - f_last : 1);
                if (next_us && (t != t0 || cu != c0))
                    xk_os_log("[litter] view cull: %.1f of %.1f litter pairs culled a frame (LITTER VIEW CULL %s)\n",
                              (double)(cu - c0) / nf, (double)(t - t0) / nf, &dpl_m6_once_cull && dpl_m6_once_cull ? "on" : "off");
                t0 = t; c0 = cu; f_last = frames;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* M6 (11-15) PER-PART CAR CULL: car parts tested / culled a frame and the shadow volumes built for them, every 5 s
         * while the counters move (all stay 0 while the switch is off). Written on the thread that builds the records (0x252250):
         * read relaxed; a 5 s delta, so a torn period is one line */
        extern int dpl_m6_part_cull __attribute__((weak));
        extern uint32_t dpl_m6_part_tested __attribute__((weak)), dpl_m6_part_culled __attribute__((weak)),
                        dpl_m6_part_shadow __attribute__((weak));
        static uint64_t next_us;
        static uint32_t t0, c0, s0, frames, f_last;
        ++frames;
        if (&dpl_m6_part_tested && &dpl_m6_part_culled && &dpl_m6_part_shadow) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint32_t t = __atomic_load_n(&dpl_m6_part_tested, __ATOMIC_RELAXED), cu = __atomic_load_n(&dpl_m6_part_culled, __ATOMIC_RELAXED),
                               sh = __atomic_load_n(&dpl_m6_part_shadow, __ATOMIC_RELAXED);
                const double nf = (double)(frames - f_last ? frames - f_last : 1);
                if (next_us && (t != t0 || cu != c0))
                    xk_os_log("[car parts] part cull: %.1f of %.1f car parts culled a frame, %.1f shadow volumes (PER-PART CAR CULL %s)\n",
                              (double)(cu - c0) / nf, (double)(t - t0) / nf, (double)(sh - s0) / nf,
                              &dpl_m6_part_cull && dpl_m6_part_cull ? "on" : "off");
                t0 = t; c0 = cu; s0 = sh; f_last = frames;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* material (11-11) PIECES TEST FIRST: smash pieces tested first / culled before their draw work in the last 5 s, every 5 s
         * while they move (both stay 0 while the switch is off). One writer: the props draw 0x19BBD0, update slot 4, on this thread.
         * (Port 11-12: the package's line logged at every frame; its README and the device plan read a 5 s line.) */
        extern uint32_t dpl_piece_calls __attribute__((weak)), dpl_piece_culled __attribute__((weak));
        static uint64_t next_us;
        static uint32_t n0, c0;
        if (&dpl_piece_calls && &dpl_piece_culled) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint32_t n = dpl_piece_calls, cu = dpl_piece_culled;
                if (next_us && n != n0)
                    MLOG("pieces: %u tested first, %u culled before their draw work in 5 s (all: %u, %u)\n",
                         (unsigned)(n - n0), (unsigned)(cu - c0), (unsigned)n, (unsigned)cu);
                n0 = n; c0 = cu;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* P2 (11-15) [d6] COUNTER: the traffic re-plan's due agents by band from the camera (FAR CARS RE-PLAN LESS's bands: near /
         * mid / far, RE-PLAN LESS FROM's distances), those it stretched and the cruise-target reads v2 kept, in the last 5 s, every 5 s
         * while they move. Counted while FAR CARS RE-PLAN LESS is on, or with DECOMP TIMERS on (decomp dpl_d6_count: the switch off,
         * the agents still banded and counted - exact). One writer: the traffic tick's re-plan 0x44930, on this thread. */
        extern uint32_t dpl_ai_replan_due[3] __attribute__((weak)), dpl_ai_replan_stretched __attribute__((weak)),
                        dpl_ai_replan_kept __attribute__((weak));
        extern int dpl_ai_far_replan __attribute__((weak)), dpl_ai_far_replan_from __attribute__((weak));
        static uint64_t next_us;
        static uint32_t d0[3], s0, k0;
        if (&dpl_ai_replan_due && &dpl_ai_replan_stretched && &dpl_ai_replan_kept) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint32_t a = dpl_ai_replan_due[0], b = dpl_ai_replan_due[1], f = dpl_ai_replan_due[2];
                const uint32_t s = dpl_ai_replan_stretched, k = dpl_ai_replan_kept;
                if (next_us && (a != d0[0] || b != d0[1] || f != d0[2]))
                    xk_os_log("[d6] re-plans due in 5 s: near %u, mid %u, far %u; stretched %u, targets kept %u (FAR CARS RE-PLAN LESS %d, FROM %d)\n",
                              (unsigned)(a - d0[0]), (unsigned)(b - d0[1]), (unsigned)(f - d0[2]), (unsigned)(s - s0), (unsigned)(k - k0),
                              &dpl_ai_far_replan ? dpl_ai_far_replan : -1, &dpl_ai_far_replan_from ? dpl_ai_far_replan_from : -1);
                d0[0] = a; d0[1] = b; d0[2] = f; s0 = s; k0 = k;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* P2 (11-12) BOX REJECT: the world step's box-box sub-box tests seen / separated by the face test (their 0x2F0E0 test
         * skipped) in the last 5 s, every 5 s while they run (both stay 0 while the switch is off). One writer: the pair pass
         * 0x18450 (decomp dpl_boxreject_hle.c), on this thread. */
        extern uint32_t dpl_boxreject_calls __attribute__((weak)), dpl_boxreject_rejected __attribute__((weak));
        extern uint32_t dpl_boxrej_skipped __attribute__((weak));   /* P2 (11-14) REJECT SKIPS THE CALL: calls not made */
        static uint64_t next_us;
        static uint32_t n0, r0, s0;
        if (&dpl_boxreject_calls && &dpl_boxreject_rejected) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint32_t n = dpl_boxreject_calls, r = dpl_boxreject_rejected, s = &dpl_boxrej_skipped ? dpl_boxrej_skipped : 0u;
                if (next_us && n != n0)
                    MLOG("box reject: %u box-box tests, %u separated by the face test, %u of their calls skipped in 5 s (all: %u, %u, %u)\n",
                         (unsigned)(n - n0), (unsigned)(r - r0), (unsigned)(s - s0), (unsigned)n, (unsigned)r, (unsigned)s);
                n0 = n; r0 = r; s0 = s;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* R443 (port, 11-15): GXM OWNER CHECK (dpl/dpl_gxmown.c): every 5 s its report - each new GXM call site off the render
         * thread once (found while the switch was on), "table full" once, and while the switch is on the 5 s summary (calls on
         * the render thread, off it, on another context, before the context). The wrappers count only while it is on; the
         * report keeps its own bases (taken at every call) and prints on this thread, never on a GXM caller's. */
        extern int dpl_gxm_own __attribute__((weak));
        extern void dpl_gxmown_report(int on) __attribute__((weak));
        static uint64_t next_us;
        if (&dpl_gxm_own && dpl_gxmown_report) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                dpl_gxmown_report(next_us && dpl_gxm_own);
                next_us = now + 5000000u;
            }
        }
    }
    {   /* P2 (11-15) WHEEL RAYS TYPED: the row 0x18AF0's calls in the last 5 s (of them on the typed body) and the candidate body
         * called most (the row's 4-entry table; in the prologue crossing the static body), a frame each, every 5 s while they move.
         * Counted with DECOMP TIMERS on (decomp dpl_sweep_split). One writer: the game thread. */
        extern uint32_t dpl_sweep_calls __attribute__((weak)), dpl_sweep_calls_typed __attribute__((weak));
        extern struct { uint32_t body, n; } dpl_sweep_hh[4] __attribute__((weak));
        static uint64_t next_us;
        static uint32_t c0, ty0, hb0, hn0, frames;
        if (&dpl_sweep_calls && &dpl_sweep_calls_typed && &dpl_sweep_hh) {
            ++frames;
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint32_t n = dpl_sweep_calls, y = dpl_sweep_calls_typed;
                unsigned top = 0;
                for (unsigned i = 1; i < 4u; ++i) if (dpl_sweep_hh[i].n > dpl_sweep_hh[top].n) top = i;
                const uint32_t hb = dpl_sweep_hh[top].body, hn = dpl_sweep_hh[top].n, hd = hb == hb0 ? hn - hn0 : hn;
                if (next_us && n != c0)
                    xk_os_log("[sweep] 0x18AF0: %u calls in 5 s (%.1f a frame, %u typed); the body called most %08X: %u (%.1f a frame)\n",
                              (unsigned)(n - c0), frames ? (double)(n - c0) / (double)frames : 0.0, (unsigned)(y - ty0), (unsigned)hb,
                              (unsigned)hd, frames ? (double)hd / (double)frames : 0.0);
                c0 = n; ty0 = y; hb0 = hb; hn0 = hn; frames = 0;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* recchain (11-12) LIGHTS AT FULL RATE (tick60 rev j (a)): the traffic light set's tick 0x23F450 (the row DplTick60Light23F450,
         * called once a game tick from the world update) and its light clock steps in the last 5 s, every 5 s while they move.
         * Ticks a step: 4 at 120 Hz; under 60 HZ GAME TICKS 2 with the switch on, 4 with it off. One writer: the game thread. */
        extern uint32_t dpl_tick60_light_calls __attribute__((weak)), dpl_tick60_light_steps __attribute__((weak));
        extern int dpl_tick60 __attribute__((weak)), dpl_tick60_lights __attribute__((weak));
        static uint64_t next_us;
        static uint32_t n0, s0;
        if (&dpl_tick60_light_calls && &dpl_tick60_light_steps) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint32_t n = dpl_tick60_light_calls, s = dpl_tick60_light_steps;
                if (next_us && n != n0)
                    xk_os_log("[lights] %u light clock steps in %u game ticks in 5 s (%.2f ticks a step; 60 HZ %d, LIGHTS AT FULL RATE %d)\n",
                              (unsigned)(s - s0), (unsigned)(n - n0), s != s0 ? (double)(n - n0) / (double)(s - s0) : 0.0,
                              &dpl_tick60 ? dpl_tick60 : -1, &dpl_tick60_lights ? dpl_tick60_lights : -1);
                n0 = n; s0 = s;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* recchain (12-24, RC-30) CHASE LOG: the chased car once a frame, read only; its lines [chaselog] come five game seconds at a time */
        extern void dpl_chaselog_frame(void) __attribute__((weak));
        if (dpl_chaselog_frame) dpl_chaselog_frame();
    }
    {   /* recchain (11-13) CHASE AIM AT FULL RATE (tick60 rev l (a)): the vehicle chase AI's ticks (0x5FD10's history push, the row
         * DplTick60ChaseHist5EFA0 from 0x6006A, under 60 HZ GAME TICKS) and its extra history pushes in the last 5 s, every 5 s while they
         * move. Pushes a tick: 1.00 with the switch on (the history spans 0.25 s, as at 120 Hz), 0 with it off. One writer: the game thread. */
        extern uint32_t dpl_tick60_chase_calls __attribute__((weak)), dpl_tick60_chase_pushes __attribute__((weak));
        extern int dpl_tick60 __attribute__((weak)), dpl_tick60_chasehist __attribute__((weak)), dpl_tick60_chasetime __attribute__((weak));
        static uint64_t next_us;
        static uint32_t n0, p0;
        if (&dpl_tick60_chase_calls && &dpl_tick60_chase_pushes) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint32_t n = dpl_tick60_chase_calls, p = dpl_tick60_chase_pushes;
                if (next_us && n != n0)
                    xk_os_log("[chase] %u chase AI ticks, %u extra history pushes in 5 s (60 HZ %d, CHASE AIM AT FULL RATE %d, CHASE TIMERS AT FULL RATE %d)\n",
                              (unsigned)(n - n0), (unsigned)(p - p0), &dpl_tick60 ? dpl_tick60 : -1,
                              &dpl_tick60_chasehist ? dpl_tick60_chasehist : -1, &dpl_tick60_chasetime ? dpl_tick60_chasetime : -1);
                n0 = n; p0 = p;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* R431 (runtime batch A1) CALL ROW CACHE: xv_call's owner-path misses a frame, every 5 s while they move, split by what they
         * resolved to (a guest function / a row or vtable HLE). Written by the owner thread only: read relaxed, a 5 s delta. */
        extern int xv_call_rowcache __attribute__((weak));
        extern unsigned xv_call_miss_guest __attribute__((weak)), xv_call_miss_row __attribute__((weak));
        static uint64_t next_us;
        static unsigned g0, r0;
        static uint32_t frames, f_last;
        ++frames;
        if (&xv_call_miss_guest && &xv_call_miss_row) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const unsigned g = __atomic_load_n(&xv_call_miss_guest, __ATOMIC_RELAXED), r = __atomic_load_n(&xv_call_miss_row, __ATOMIC_RELAXED);
                const double nf = (double)(frames - f_last ? frames - f_last : 1);
                if (next_us && (g != g0 || r != r0))
                    xk_os_log("[call] owner misses a frame: %.1f guest, %.1f row (CALL ROW CACHE %s)\n",
                              (double)(g - g0) / nf, (double)(r - r0) / nf, &xv_call_rowcache && xv_call_rowcache ? "on" : "off");
                g0 = g; r0 = r; f_last = frames;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* material (10-30): DEBRIS DENSITY / DEBRIS TIMING - with DEBRIS TIMING on, the debris spawn 0x120850's calls and the
         * pieces asked / allowed a frame, every 5 s */
        extern int dpl_debris_density __attribute__((weak));
        extern uint32_t dpl_debris_timing __attribute__((weak)), dpl_debris_calls __attribute__((weak)),
                        dpl_debris_asked __attribute__((weak)), dpl_debris_allowed __attribute__((weak));
        static uint64_t next_us;
        static uint32_t c0, a0, l0, frames, f_last;
        ++frames;
        if (&dpl_debris_density && &dpl_debris_timing && &dpl_debris_calls && &dpl_debris_asked && &dpl_debris_allowed) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const double nf = (double)(frames - f_last ? frames - f_last : 1);
                if (next_us && dpl_debris_timing)
                    xk_os_log("[debris] density %d%%: %.2f spawns a frame, pieces asked %.2f, allowed %.2f a frame (%u / %u in 5 s)\n",
                              100 - 25 * (dpl_debris_density < 0 ? 0 : dpl_debris_density > 3 ? 3 : dpl_debris_density),
                              (double)(dpl_debris_calls - c0) / nf, (double)(dpl_debris_asked - a0) / nf,
                              (double)(dpl_debris_allowed - l0) / nf, dpl_debris_allowed - l0, dpl_debris_asked - a0);
                c0 = dpl_debris_calls; a0 = dpl_debris_asked; l0 = dpl_debris_allowed; f_last = frames;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* r297 (recchain 20): the native record adds' counters every 5 s, for the RECORD NATIVE A/B */
        extern uint32_t dpl_radd_native_recs __attribute__((weak)), dpl_radd_native_replays __attribute__((weak)),
                        dpl_radd_native_aborts __attribute__((weak)), dpl_radd_native_flushes __attribute__((weak));
        extern int dpl_radd_native __attribute__((weak));
        static uint64_t next_us;
        static uint32_t f0, r0, p0, a0;
        const uint64_t now = sceKernelGetProcessTimeWide();
        if (&dpl_radd_native_flushes && &dpl_radd_native && now >= next_us) {
            if (next_us) {
                xk_os_log("[radd] record native %s: %u flushes, %u records native, %u run again, %u aborted in 5 s\n",
                          dpl_radd_native ? "on" : "off", dpl_radd_native_flushes - f0, dpl_radd_native_recs - r0,
                          dpl_radd_native_replays - p0, dpl_radd_native_aborts - a0);
                /* r307 (recchain): where the native record adds abort, most first (legend decomp/results/radd_abort_sites.txt) */
                extern unsigned dpl_radd_abort_text(char *out, unsigned cap) __attribute__((weak));
                if (dpl_radd_abort_text) { char t[200]; if (dpl_radd_abort_text(t, sizeof t)) xk_os_log("[radd] aborts by site: %s\n", t); }
            }
            f0 = dpl_radd_native_flushes; r0 = dpl_radd_native_recs; p0 = dpl_radd_native_replays; a0 = dpl_radd_native_aborts;
            next_us = now + 5000000u;
        }
    }
    {   /* P2 (10-30): SKY TYPED TIMING - the sky / time-of-day update's four rows (dpl_lod_skyenv_hle.c), ms a frame each,
         * from the typed rows (SKY TYPED on) or from the verbatim copies (off: dpl_lod_skyenvc_hle.c), every 5 s */
        extern uint32_t dpl_skyenv_timing __attribute__((weak));
        extern int dpl_skyenv_typed __attribute__((weak));
        extern uint64_t dpl_skye_typed_us[4] __attribute__((weak));
        extern uint64_t dpl_skye_1a30a0_total_us __attribute__((weak)), dpl_skye_f45f0_total_us __attribute__((weak)),
                        dpl_skye_b6c60_total_us __attribute__((weak)), dpl_skye_b70d0_total_us __attribute__((weak));
        static uint64_t next_us, u0[4];
        static uint32_t frames, f_last;
        ++frames;
        if (&dpl_skyenv_timing && &dpl_skyenv_typed && dpl_skye_typed_us) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const int on = dpl_skyenv_typed != 0;
                const uint64_t u[4] = { dpl_skye_typed_us[0] + dpl_skye_1a30a0_total_us, dpl_skye_typed_us[1] + dpl_skye_f45f0_total_us,
                                        dpl_skye_typed_us[2] + dpl_skye_b6c60_total_us, dpl_skye_typed_us[3] + dpl_skye_b70d0_total_us };
                const double nf = (double)(frames - f_last ? frames - f_last : 1);
                if (next_us && dpl_skyenv_timing)
                    xk_os_log("[sky] typed %s, ms a frame: 1A30A0 %.3f / F45F0 %.3f / B6C60 %.3f / B70D0 %.3f (all %.3f)\n",
                              on ? "on" : "off", (double)(u[0] - u0[0]) / nf / 1000.0, (double)(u[1] - u0[1]) / nf / 1000.0,
                              (double)(u[2] - u0[2]) / nf / 1000.0, (double)(u[3] - u0[3]) / nf / 1000.0,
                              (double)(u[0] + u[1] + u[2] + u[3] - u0[0] - u0[1] - u0[2] - u0[3]) / nf / 1000.0);
                for (int i = 0; i < 4; ++i) u0[i] = u[i];
                f_last = frames;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* M4 (10-30): CAR VISUAL TIMING - the per-car visual update 0x21ADA0 (dpl_lod_carv_hle.c; decomp src/dpl_lod_hle.c;
         * the car controller step 0x1FCAF0 inside it stays lifted), ms a frame and calls a frame, from the typed row (CAR
         * VISUAL TYPED on) or from the verbatim copy (off: dpl_lod_carvc_hle.c), every 5 s */
        extern uint32_t dpl_carv_timing __attribute__((weak));
        extern int dpl_carv_typed __attribute__((weak));
        extern uint64_t dpl_carv_typed_us[1] __attribute__((weak));
        extern uint32_t dpl_carv_typed_n[1] __attribute__((weak));
        extern uint64_t dpl_carv_21ada0_total_us __attribute__((weak));
        extern uint32_t dpl_carv_21ada0_calls __attribute__((weak));
        static uint64_t next_us, u0; static uint32_t n0;
        static uint32_t frames, f_last;
        ++frames;
        if (&dpl_carv_timing && &dpl_carv_typed && dpl_carv_typed_us && dpl_carv_typed_n && &dpl_carv_21ada0_total_us) {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now >= next_us) {
                const uint64_t u = dpl_carv_typed_us[0] + dpl_carv_21ada0_total_us;
                const uint32_t n = dpl_carv_typed_n[0] + dpl_carv_21ada0_calls;
                const double nf = (double)(frames - f_last ? frames - f_last : 1);
                if (next_us && dpl_carv_timing)
                    xk_os_log("[carv] typed %s, ms a frame: 21ADA0 %.3f (%.1f calls)\n", dpl_carv_typed ? "on" : "off",
                              (double)(u - u0) / nf / 1000.0, (double)(n - n0) / nf);
                u0 = u; n0 = n;
                f_last = frames;
                next_us = now + 5000000u;
            }
        }
    }
    {   /* port (12-14, ADD83 AN6; M6's words: worldstep_contact_m618_1214, section 6): the bodies of the physics world, looked at once a frame. Here = the game thread between two
         * frames, after the last world step of the frame before. Read only; in gameplay only; not while PHYS LAG may run the step on another thread. State word +1C4h: 65h awake, 78h asleep */
        extern int dpl_phys_lag __attribute__((weak)); static uint64_t next_us; static uint32_t n, sum, all, hi, hi_all, odd;
        if (dpl_render_get(DPL_RS_STATE) == 0x93 && !(&dpl_phys_lag && dpl_phys_lag)) {
#define WS_OK(p) ((p) >= 0x80000000u && (p) < 0x83FFF000u && !((p) & 3u))
            const uint32_t w = X_M32(0x3F1380u), s = WS_OK(w) ? X_M32(w + 0x1FCu) : 0u, l = WS_OK(s) ? X_M32(s + 8u) : 0u;
            if (WS_OK(l)) {
                const uint32_t b = X_M32(l + 0x24u), e = X_M32(l + 0x10u); uint32_t awake = 0, k = 0;
                if (WS_OK(b) && WS_OK(e) && e >= b && e - b <= 4096u) {
                    for (uint32_t a = b; a < e; a += 4u) { const uint32_t o = X_M32(a); if (!WS_OK(o)) { ++odd; break; } ++k; awake += X_M32(o + 0x1C4u) == 0x65u; }
                    ++n; sum += awake; all += k; if (awake > hi) hi = awake; if (k > hi_all) hi_all = k;
                } else if (b != e) ++odd;
            }
#undef WS_OK
        }
        const uint64_t now = sceKernelGetProcessTimeWide();
        if (now >= next_us) {
            if (next_us && (n || odd)) xk_os_log("[bodies] awake %.1f (highest %u) of %.1f (highest %u) in the physics world, %u frames looked at%s\n", (double)sum / (n ? n : 1), hi, (double)all / (n ? n : 1), hi_all, n, odd ? "; some lists did not read" : "");
            n = sum = all = hi = hi_all = odd = 0; next_us = now + 5000000u;
        }
    }
    {   /* r301: the night's hand-offs' counters every 5 s (material R3's ssf a frame; the agents' and the vehicles' parts) */
        extern uint32_t dpl_ssf_calls __attribute__((weak)), dpl_ssf_empty __attribute__((weak)), dpl_ssf_entries __attribute__((weak));
        extern uint32_t dpl_agents_par_runs __attribute__((weak)), dpl_agents_par_serial __attribute__((weak));
        extern uint32_t dpl_vehpar_frames __attribute__((weak)), dpl_vehpar_cars __attribute__((weak)), dpl_vehpar_serial_cars __attribute__((weak)),
                        dpl_vehpar_jobs __attribute__((weak)), dpl_vehpar_jobs_real __attribute__((weak)),
                        dpl_vehpar_djobs __attribute__((weak)), dpl_vehpar_djobs_real __attribute__((weak)), dpl_vehpar_drecs __attribute__((weak));
        extern int dpl_agents_par __attribute__((weak)), dpl_veh_par __attribute__((weak)), dpl_veh_par_jobs __attribute__((weak));
        extern int dpl_entity_par __attribute__((weak));
        extern uint32_t dpl_entity_par_runs __attribute__((weak)), dpl_entity_par_serial __attribute__((weak)),
                        dpl_entity_par_parted __attribute__((weak)), dpl_entity_par_chained __attribute__((weak)),
                        dpl_entpar_fallbacks __attribute__((weak)), dpl_entity_par_fail __attribute__((weak));
        extern void (*dpl_entpar_log)(const char *) __attribute__((weak));
        static uint32_t e0[6];
        if (&dpl_entpar_log && !dpl_entpar_log) dpl_entpar_log = entpar_log;   /* r304: the entity loop's [fail] lines */
        static uint64_t next_us;
        static uint32_t frames, f_last, s0[3], g0[2], v0[8];
        ++frames;
        const uint64_t now = sceKernelGetProcessTimeWide();
        if (now >= next_us) {
            const uint32_t nf = frames - f_last ? frames - f_last : 1;
            const uint32_t s[3] = { &dpl_ssf_calls ? dpl_ssf_calls : 0, &dpl_ssf_empty ? dpl_ssf_empty : 0, &dpl_ssf_entries ? dpl_ssf_entries : 0 };
            const uint32_t g[2] = { &dpl_agents_par_runs ? dpl_agents_par_runs : 0, &dpl_agents_par_serial ? dpl_agents_par_serial : 0 };
            const uint32_t v[8] = { &dpl_vehpar_frames ? dpl_vehpar_frames : 0, &dpl_vehpar_cars ? dpl_vehpar_cars : 0,
                                    &dpl_vehpar_serial_cars ? dpl_vehpar_serial_cars : 0, &dpl_vehpar_jobs ? dpl_vehpar_jobs : 0,
                                    &dpl_vehpar_jobs_real ? dpl_vehpar_jobs_real : 0, &dpl_vehpar_djobs ? dpl_vehpar_djobs : 0,
                                    &dpl_vehpar_djobs_real ? dpl_vehpar_djobs_real : 0, &dpl_vehpar_drecs ? dpl_vehpar_drecs : 0 };
            if (next_us) {
                extern int dpl_emit_native __attribute__((weak)); extern uint32_t dpl_emit_n[3] __attribute__((weak));   /* material (12-12): spawned (native only), most steps owed, calls; taken and cleared here */
                if (&dpl_emit_native) {
                    xk_os_log("[emitters] a frame: %.1f stepped, %.1f particles spawned%s; most steps owed by one %u in 5 s\n", (double)dpl_emit_n[2] / nf,
                              (double)dpl_emit_n[0] / nf, &dpl_emit_native && dpl_emit_native ? "" : " (counted only with EMITTER STEP NATIVE on)", dpl_emit_n[1]);
                    dpl_emit_n[0] = dpl_emit_n[1] = dpl_emit_n[2] = 0;
                }
                if (workers_off()) xk_os_log("[par] [fail] WORKER THREADS is OFF (env.txt DPL_PAR=0, from SPECIAL CONFIGURATIONS): every helper's work runs on core 0, the fps is not this build's\n");
                {   /* port (12-12, ADD65; the road 12-14, RC-15): five exact rows' counters: taken natively, left to the old code; they count only with their switch on */
                    extern int dpl_part_native __attribute__((weak)), dpl_ground_native __attribute__((weak)),
                               dpl_matprod_native __attribute__((weak)), dpl_snd_idle __attribute__((weak)), dpl_road_native __attribute__((weak));
                    extern uint32_t dpl_part_n[2] __attribute__((weak)), dpl_ground_n[2] __attribute__((weak)),
                                    dpl_matprod_n[2] __attribute__((weak)), dpl_sndidle_n[2] __attribute__((weak)), dpl_road_n[2] __attribute__((weak));
                    static uint32_t n0[5][2];
                    int *const sw[5] = { &dpl_part_native, &dpl_ground_native, &dpl_matprod_native, &dpl_snd_idle, &dpl_road_native };
                    uint32_t *const n[5] = { dpl_part_n, dpl_ground_n, dpl_matprod_n, dpl_sndidle_n, dpl_road_n };
                    double d[5][2]; const char *st[5];
                    for (int i = 0; i < 5; ++i) {
                        st[i] = !sw[i] || !n[i] ? "none" : *sw[i] ? "on" : "off";
                        for (int k = 0; k < 2; ++k) { const uint32_t w = n[i] ? n[i][k] : 0; d[i][k] = (double)(w - n0[i][k]) / nf; n0[i][k] = w; }
                    }
                    xk_os_log("[natives] a frame, native / left to the old code: particles %s %.1f / %.1f, ground %s %.1f / %.1f, matrix %s %.1f / %.1f, sound %s %.1f / %.1f, road %s %.1f / %.1f (sound: stretches / voices stepped over)\n",
                              st[0], d[0][0], d[0][1], st[1], d[1][0], d[1][1], st[2], d[2][0], d[2][1], st[3], d[3][0], d[3][1], st[4], d[4][0], d[4][1]);
                    extern int dpl_pairs_native __attribute__((weak)); extern uint32_t dpl_pairs_n[2] __attribute__((weak)); static uint32_t pn0[2];   /* m6 (12-14): PAIR WALK NATIVE; two calls a physics step */
                    if (&dpl_pairs_native && dpl_pairs_n) {
                        if (dpl_pairs_native) xk_os_log("[pairs] a frame: %.1f calls native, %.1f left to the old code\n", (double)(dpl_pairs_n[0] - pn0[0]) / nf, (double)(dpl_pairs_n[1] - pn0[1]) / nf);
                        pn0[0] = dpl_pairs_n[0]; pn0[1] = dpl_pairs_n[1];
                    }
                    extern int dpl_keysearch_native __attribute__((weak)); extern uint32_t dpl_keysearch_n[2] __attribute__((weak)); static uint32_t kn0[2];   /* m6 (12-16): KEY SEARCH NATIVE; ~12-40 calls a frame with people around */
                    if (&dpl_keysearch_native && dpl_keysearch_n) {
                        if (dpl_keysearch_native) xk_os_log("[keysearch] a frame: %.1f calls native, %.1f left to the old code\n", (double)(dpl_keysearch_n[0] - kn0[0]) / nf, (double)(dpl_keysearch_n[1] - kn0[1]) / nf);
                        kn0[0] = dpl_keysearch_n[0]; kn0[1] = dpl_keysearch_n[1];
                    }
                    extern int dpl_ds_fast __attribute__((weak)), dpl_ds_fast_line(char *b, unsigned cap) __attribute__((weak));
                    if (&dpl_ds_fast && dpl_ds_fast_line) { char ds[512]; if (dpl_ds_fast_line(ds, sizeof ds) > 0) xk_os_log("%s", ds); }   /* Port (12-18): SOUND CALLS FAST PATH */
                    extern int dpl_ws_split __attribute__((weak));   /* physics (12-18): GROUND PASS SPLIT; up to 10 substeps a frame fork */
                    extern uint32_t dpl_ws_passes __attribute__((weak)), dpl_ws_forks __attribute__((weak)), dpl_ws_bodies_part __attribute__((weak)), dpl_ws_bodies_core0 __attribute__((weak)),
                        dpl_ws_tails __attribute__((weak)), dpl_ws_skip_small __attribute__((weak)), dpl_ws_skip_guard __attribute__((weak)), dpl_ws_skip_busy __attribute__((weak)),
                        dpl_ws_tb[5] __attribute__((weak)), dpl_ws_fail __attribute__((weak)), dpl_ws_fsp_odd __attribute__((weak)), dpl_ws_start_fail __attribute__((weak)),
                        dpl_ws_w_fork[4] __attribute__((weak)), dpl_ws_w_busy[4] __attribute__((weak)), dpl_ws_gq_n[2] __attribute__((weak)), dpl_ws_gq_why[6] __attribute__((weak));
                    static uint32_t ws0[32];
                    if (&dpl_ws_split && dpl_ws_tb && dpl_ws_w_fork && dpl_ws_w_busy && dpl_ws_gq_n && dpl_ws_gq_why) {
                        const uint32_t w1[32] = { dpl_ws_passes, dpl_ws_forks, dpl_ws_bodies_part, dpl_ws_bodies_core0, dpl_ws_tails, dpl_ws_skip_small, dpl_ws_skip_guard, dpl_ws_skip_busy,
                            dpl_ws_tb[0] + dpl_ws_tb[1] + dpl_ws_tb[2] + dpl_ws_tb[3] + dpl_ws_tb[4], dpl_ws_fail, dpl_ws_fsp_odd, dpl_ws_start_fail,
                            dpl_ws_w_fork[0], dpl_ws_w_fork[1], dpl_ws_w_fork[2], dpl_ws_w_busy[0], dpl_ws_w_busy[1], dpl_ws_w_busy[2],
                            dpl_ws_gq_n[0], dpl_ws_gq_n[1], dpl_ws_gq_why[0], dpl_ws_gq_why[1], dpl_ws_gq_why[2], dpl_ws_gq_why[3], dpl_ws_gq_why[4], dpl_ws_gq_why[5] };
                        uint32_t d[32]; for (int k = 0; k < 32; ++k) d[k] = w1[k] - ws0[k];
                        if (dpl_ws_split) {
                            xk_os_log("[wssplit] a frame: %.1f passes, %.1f forks, %.1f bodies on the helper, %.1f on core 0, %.1f contact tails; 5 s: skips small %u guard %u busy %u, "
                                "taken back %u, fail %u, x87 odd %u, start refused %u\n", (double)d[0] / nf, (double)d[1] / nf, (double)d[2] / nf, (double)d[3] / nf, (double)d[4] / nf,
                                d[5], d[6], d[7], d[8], d[9], d[10], d[11]);
                            xk_os_log("[wssplit] 5 s by typed worker (0 / 1 / 2): forks %u / %u / %u, found busy %u / %u / %u; helper queries %u / %u, why %u %u %u %u %u %u\n",
                                d[12], d[13], d[14], d[15], d[16], d[17], d[18], d[19], d[20], d[21], d[22], d[23], d[24], d[25]);
                        }
                        for (int k = 0; k < 32; ++k) ws0[k] = w1[k];
                    }
                    extern int dpl_animnat_native __attribute__((weak)); extern uint32_t dpl_animnat_n[3] __attribute__((weak)); static uint32_t an0[3];   /* recchain (12-17): BONE KEYS NATIVE; ~100 key-pair calls a frame with people around */
                    if (&dpl_animnat_native && dpl_animnat_n) {
                        if (dpl_animnat_native) xk_os_log("[animnat] a frame: %.1f key-pair calls native, %.1f key times native (other callers), %.1f rotation keys native\n", (double)(dpl_animnat_n[0] - an0[0]) / nf, (double)(dpl_animnat_n[1] - an0[1]) / nf, (double)(dpl_animnat_n[2] - an0[2]) / nf);
                        an0[0] = dpl_animnat_n[0]; an0[1] = dpl_animnat_n[1]; an0[2] = dpl_animnat_n[2];
                    }
                    extern int dpl_matswitch __attribute__((weak)); extern uint32_t dpl_matswitch_n[4] __attribute__((weak)); static uint32_t msn0[4];   /* material (12-22, MA-41): MATERIAL SWITCH NATIVE */
                    if (&dpl_matswitch && dpl_matswitch_n) {
                        if (dpl_matswitch) xk_os_log("[matsw] a frame: %.1f binds and %.1f applies native; %u slow blocks, %u left to the old code (0 expected)\n", (double)(dpl_matswitch_n[0] - msn0[0]) / nf, (double)(dpl_matswitch_n[1] - msn0[1]) / nf, dpl_matswitch_n[2] - msn0[2], dpl_matswitch_n[3] - msn0[3]);
                        for (int q_ = 0; q_ < 4; ++q_) msn0[q_] = dpl_matswitch_n[q_];
                    }
                    extern int dpl_occ_nat __attribute__((weak)); extern uint32_t dpl_occ_n[8] __attribute__((weak)); static uint32_t ocn0[8];   /* M6 (12-22, BA371): OCCLUSION SHAPES NATIVE */
                    if (&dpl_occ_nat && dpl_occ_n) {
                        if (dpl_occ_nat) xk_os_log("[occnat] a frame: %.1f shapes native: %.1f outside the view, %.1f too small, %.1f hidden, %.1f kept, %.1f list full; %.1f cuts; %u calls left to the old code\n", (double)(dpl_occ_n[0] - ocn0[0]) / nf, (double)(dpl_occ_n[2] - ocn0[2]) / nf, (double)(dpl_occ_n[3] - ocn0[3]) / nf, (double)(dpl_occ_n[4] - ocn0[4]) / nf, (double)(dpl_occ_n[5] - ocn0[5]) / nf, (double)(dpl_occ_n[1] - ocn0[1]) / nf, (double)(dpl_occ_n[7] - ocn0[7]) / nf, dpl_occ_n[6] - ocn0[6]);
                        for (int q_ = 0; q_ < 8; ++q_) ocn0[q_] = dpl_occ_n[q_];
                    }
                    extern int dpl_hudev_nat __attribute__((weak)); extern uint32_t dpl_hudev_n[8] __attribute__((weak)); static uint32_t hen0[8];   /* M6 (12-22, BA336 5): HUD EVENTS NATIVE */
                    if (&dpl_hudev_nat && dpl_hudev_n) {
                        if (dpl_hudev_nat) xk_os_log("[hudev] a frame: %.2f walks, %.1f map markers, %.1f events, %.2f gauge sets, %.2f fades, %.1f digits native; %.2f given back to the old code, %.1f pieces by the old code\n", (double)(dpl_hudev_n[0] - hen0[0]) / nf, (double)(dpl_hudev_n[1] - hen0[1]) / nf, (double)(dpl_hudev_n[2] - hen0[2]) / nf, (double)(dpl_hudev_n[3] - hen0[3]) / nf, (double)(dpl_hudev_n[4] - hen0[4]) / nf, (double)(dpl_hudev_n[5] - hen0[5]) / nf, (double)(dpl_hudev_n[6] - hen0[6]) / nf, (double)(dpl_hudev_n[7] - hen0[7]) / nf);
                        for (int q_ = 0; q_ < 8; ++q_) hen0[q_] = dpl_hudev_n[q_];
                    }
                    extern int dpl_viewrec_nat __attribute__((weak)); extern uint32_t dpl_viewrec_n[5] __attribute__((weak)); static uint32_t vrn0[5];   /* M6 (12-21, BA332): DRAW RECORDS NATIVE */
                    if (&dpl_viewrec_nat && dpl_viewrec_n) {
                        if (dpl_viewrec_nat) xk_os_log("[viewrec] a frame: %.1f draw records native (%.1f near), %.1f given back to the old code (light set %.1f, arena %.1f), %.1f clone parts by the old code\n", (double)(dpl_viewrec_n[0] - vrn0[0]) / nf, (double)(dpl_viewrec_n[3] - vrn0[3]) / nf, (double)(dpl_viewrec_n[1] - vrn0[1] + dpl_viewrec_n[2] - vrn0[2]) / nf, (double)(dpl_viewrec_n[1] - vrn0[1]) / nf, (double)(dpl_viewrec_n[2] - vrn0[2]) / nf, (double)(dpl_viewrec_n[4] - vrn0[4]) / nf);
                        for (int q_ = 0; q_ < 5; ++q_) vrn0[q_] = dpl_viewrec_n[q_];
                    }
                    extern int dpl_ray_native __attribute__((weak)); extern uint32_t dpl_ray_n[2] __attribute__((weak)); static uint32_t ryn0[2];   /* material (12-22): RAY WALK NATIVE */
                    if (&dpl_ray_native && dpl_ray_n) {
                        if (dpl_ray_native) xk_os_log("[raynat] a frame: %.1f ground height rays native, %.1f given back to the old code\n", (double)(dpl_ray_n[0] - ryn0[0]) / nf, (double)(dpl_ray_n[1] - ryn0[1]) / nf);
                        ryn0[0] = dpl_ray_n[0]; ryn0[1] = dpl_ray_n[1];
                    }
                    extern int dpl_fxglow_native __attribute__((weak)); extern uint32_t dpl_fxglow_n[6] __attribute__((weak)); static uint32_t fxg0[6];   /* recchain (12-23): LIGHT GLOWS NATIVE */
                    if (&dpl_fxglow_native && dpl_fxglow_n) {
                        if (dpl_fxglow_native) xk_os_log("[fxglow] a frame: %.2f calls native, %.2f made again; %.1f light quads, %.1f glow models, %.1f out of view, %.1f lights with the list full\n", (double)(dpl_fxglow_n[0] - fxg0[0]) / nf, (double)(dpl_fxglow_n[1] - fxg0[1]) / nf, (double)(dpl_fxglow_n[2] - fxg0[2]) / nf, (double)(dpl_fxglow_n[3] - fxg0[3]) / nf, (double)(dpl_fxglow_n[4] - fxg0[4]) / nf, (double)(dpl_fxglow_n[5] - fxg0[5]) / nf);
                        for (int q_ = 0; q_ < 6; ++q_) fxg0[q_] = dpl_fxglow_n[q_];
                    }
                    extern int dpl_ringclr_native __attribute__((weak)); extern uint32_t dpl_ringclr_n[3] __attribute__((weak)); static uint32_t rcl0[3];   /* recchain (12-22): RING CLEAR NATIVE; no line = no hit made particles */
                    if (&dpl_ringclr_native && dpl_ringclr_n) {
                        if (dpl_ringclr_native && dpl_ringclr_n[0] != rcl0[0]) xk_os_log("[ringclr] %u particle rings cleared, %u places copied, %u rings built the old way\n", dpl_ringclr_n[0] - rcl0[0], dpl_ringclr_n[1] - rcl0[1], dpl_ringclr_n[2] - rcl0[2]);
                        for (int q_ = 0; q_ < 3; ++q_) rcl0[q_] = dpl_ringclr_n[q_];
                    }
                    extern int dpl_pathnat_native __attribute__((weak)); extern uint32_t dpl_pathnat_n[4] __attribute__((weak)); static uint32_t pan0[4];   /* recchain (12-22): PATH SEARCH NATIVE; 0 = no cop looks for a way */
                    if (&dpl_pathnat_native && dpl_pathnat_n) {
                        if (dpl_pathnat_native) xk_os_log("[pathnat] a frame: %.2f searches, %.1f steps, %.1f places looked at native; %u calls left to the old code\n", (double)(dpl_pathnat_n[0] - pan0[0]) / nf, (double)(dpl_pathnat_n[1] - pan0[1]) / nf, (double)(dpl_pathnat_n[2] - pan0[2]) / nf, dpl_pathnat_n[3] - pan0[3]);
                        for (int q_ = 0; q_ < 4; ++q_) pan0[q_] = dpl_pathnat_n[q_];
                    }
                    extern int dpl_cullnat_native __attribute__((weak)); extern uint32_t dpl_cullnat_n[4] __attribute__((weak)); static uint32_t cun0[4];   /* recchain (12-22): CULL ALL NATIVE */
                    if (&dpl_cullnat_native && dpl_cullnat_n) {
                        if (dpl_cullnat_native) xk_os_log("[cullall] a frame: %.1f objects tested native, %.1f drawn, %.1f shadow boxes, %.1f beyond the draw distance\n", (double)(dpl_cullnat_n[0] - cun0[0]) / nf, (double)(dpl_cullnat_n[1] - cun0[1]) / nf, (double)(dpl_cullnat_n[2] - cun0[2]) / nf, (double)(dpl_cullnat_n[3] - cun0[3]) / nf);
                        for (int q_ = 0; q_ < 4; ++q_) cun0[q_] = dpl_cullnat_n[q_];
                    }
                    extern int dpl_sprnat_native __attribute__((weak)); extern uint32_t dpl_sprnat_n[7] __attribute__((weak)); static uint32_t spn0[7];   /* recchain (12-21): SPRITES NATIVE; 0 sky calls = no sky drawn */
                    if (&dpl_sprnat_native && dpl_sprnat_n) {
                        if (dpl_sprnat_native) xk_os_log("[sprnat] a frame: sky %.1f calls %.0f pieces, effects %.1f calls %.0f sprites, flares %.1f calls %.0f layers native; %.1f calls left to the old code\n", (double)(dpl_sprnat_n[0] - spn0[0]) / nf, (double)(dpl_sprnat_n[3] - spn0[3]) / nf, (double)(dpl_sprnat_n[1] - spn0[1]) / nf, (double)(dpl_sprnat_n[4] - spn0[4]) / nf, (double)(dpl_sprnat_n[2] - spn0[2]) / nf, (double)(dpl_sprnat_n[5] - spn0[5]) / nf, (double)(dpl_sprnat_n[6] - spn0[6]) / nf);
                        for (int q_ = 0; q_ < 7; ++q_) spn0[q_] = dpl_sprnat_n[q_];
                    }
                    extern int dpl_boxes_native __attribute__((weak)), dpl_motion_native __attribute__((weak)); extern uint32_t dpl_boxes_n[3] __attribute__((weak)), dpl_boxes_back[3] __attribute__((weak)), dpl_motion_n[3] __attribute__((weak)), dpl_motion_back[3] __attribute__((weak)); static uint32_t prn0[12];   /* Physics (12-22): PROP PAIRS / PROP MOTION NATIVE; 0 bodies stepped = nothing awake */
                    if (dpl_boxes_n && dpl_boxes_back && dpl_motion_n && dpl_motion_back) {
                        uint32_t p_[12]; for (int q_ = 0; q_ < 3; ++q_) { p_[q_] = dpl_boxes_n[q_]; p_[3 + q_] = dpl_boxes_back[q_]; p_[6 + q_] = dpl_motion_n[q_]; p_[9 + q_] = dpl_motion_back[q_]; }
                        if ((&dpl_boxes_native && dpl_boxes_native) || (&dpl_motion_native && dpl_motion_native)) xk_os_log("[propnat] a frame: %.1f pairs tested, %.1f walks, %.1f broad passes, %.1f bodies stepped; 5 s given back: %u pairs, %u walks, %u broad, %u steps, %u boxes\n", (double)(p_[0] - prn0[0]) / nf, (double)(p_[1] - prn0[1]) / nf, (double)(p_[2] - prn0[2]) / nf, (double)(p_[6] - prn0[6]) / nf, p_[3] - prn0[3], p_[4] - prn0[4], p_[5] - prn0[5], p_[9] - prn0[9], p_[11] - prn0[11]);
                        for (int q_ = 0; q_ < 12; ++q_) prn0[q_] = p_[q_];
                    }
                    extern int dpl_solver_native __attribute__((weak)); extern uint32_t dpl_solver_n[8] __attribute__((weak)), dpl_solver_back[8] __attribute__((weak)), dpl_solver_singular __attribute__((weak)); static uint32_t svn0[17];   /* Physics (12-22): PROP SOLVER NATIVE; 0 calls = nothing hit */
                    if (&dpl_solver_native && dpl_solver_n && dpl_solver_back) {
                        uint32_t b_ = 0; for (int q_ = 0; q_ < 8; ++q_) b_ += dpl_solver_back[q_] - svn0[8 + q_];
                        if (dpl_solver_native) xk_os_log("[solvnat] a frame: %.1f joint groups solved, %.1f joint pushes, %.1f contacts answered (%.1f prepared); 5 s: %u given back to the typed code, %u singular\n", (double)(dpl_solver_n[0] - svn0[0]) / nf, (double)(dpl_solver_n[3] - svn0[3]) / nf, (double)(dpl_solver_n[6] - svn0[6]) / nf, (double)(dpl_solver_n[7] - svn0[7]) / nf, b_, dpl_solver_singular - svn0[16]);
                        for (int q_ = 0; q_ < 8; ++q_) { svn0[q_] = dpl_solver_n[q_]; svn0[8 + q_] = dpl_solver_back[q_]; } svn0[16] = dpl_solver_singular;
                    }
                    extern int dpl_pose_native __attribute__((weak)); extern uint32_t dpl_pose_n[6] __attribute__((weak)); static uint32_t psn0[6];   /* recchain (12-20): POSE MATHS NATIVE; 0 calls = nobody near enough to pose */
                    if (&dpl_pose_native && dpl_pose_n) {
                        if (dpl_pose_native) xk_os_log("[posenat] a frame: %.1f animation updates, %.1f shared clips, %.1f skeletons, %.1f single bones native; %.0f bones sampled, %.1f calls to the typed body\n", (double)(dpl_pose_n[0] - psn0[0]) / nf, (double)(dpl_pose_n[1] - psn0[1]) / nf, (double)(dpl_pose_n[2] - psn0[2]) / nf, (double)(dpl_pose_n[3] - psn0[3]) / nf, (double)(dpl_pose_n[4] - psn0[4]) / nf, (double)(dpl_pose_n[5] - psn0[5]) / nf);
                        for (int q_ = 0; q_ < 6; ++q_) psn0[q_] = dpl_pose_n[q_];
                    }
                    extern int dpl_sndnat_native __attribute__((weak)); extern uint32_t dpl_sndnat_n[4] __attribute__((weak)); static uint32_t sdn0[4];   /* recchain (12-20): SOUND PASS NATIVE; ~100-200 voices a frame in a chase */
                    if (&dpl_sndnat_native && dpl_sndnat_n) {
                        if (dpl_sndnat_native) xk_os_log("[sndnat] a frame: %.1f voices played native, %.1f out of range native, %.1f to the typed body, %.1f logs\n", (double)(dpl_sndnat_n[0] - sdn0[0]) / nf, (double)(dpl_sndnat_n[1] - sdn0[1]) / nf, (double)(dpl_sndnat_n[2] - sdn0[2]) / nf, (double)(dpl_sndnat_n[3] - sdn0[3]) / nf);
                        for (int q_ = 0; q_ < 4; ++q_) sdn0[q_] = dpl_sndnat_n[q_];
                    }
                    extern int dpl_sort_native_2a __attribute__((weak)); extern uint32_t dpl_sort_native_2a_runs __attribute__((weak)), dpl_sort_native_fallbacks __attribute__((weak)); static uint32_t s2a0[2];   /* recchain (12-19): SORT NATIVE NIGHT; ~1 a frame at night, 0 by day */
                    if (&dpl_sort_native_2a && &dpl_sort_native_2a_runs && &dpl_sort_native_fallbacks) {
                        if (dpl_sort_native_2a) xk_os_log("[sort2a] a frame: %.2f night lists sorted native, %.2f lists still refused\n", (double)(dpl_sort_native_2a_runs - s2a0[0]) / nf, (double)(dpl_sort_native_fallbacks - s2a0[1]) / nf);
                        s2a0[0] = dpl_sort_native_2a_runs; s2a0[1] = dpl_sort_native_fallbacks;
                    }
                    extern int dpl_phys236750_native __attribute__((weak)); extern uint32_t dpl_phys236750_calls __attribute__((weak)); static uint32_t pp0;   /* physics (12-17, PH-31 rev 2): PATH POINT NATIVE; ~100-200 calls a frame in traffic */
                    if (&dpl_phys236750_native && &dpl_phys236750_calls) {
                        if (dpl_phys236750_native) xk_os_log("[pathpt] a frame: %.1f calls native\n", (double)(dpl_phys236750_calls - pp0) / nf);
                        pp0 = dpl_phys236750_calls;
                    }
                    extern int dpl_search_native __attribute__((weak)), dpl_csound_native __attribute__((weak)); extern uint32_t dpl_search_n[2] __attribute__((weak)), dpl_csound_n[2] __attribute__((weak)); static uint32_t sn0[4];   /* m6 (12-14): CAR SEARCH NATIVE, CONTACT SOUND NATIVE */
                    if (&dpl_search_native && dpl_search_n && &dpl_csound_native && dpl_csound_n) {
                        if (dpl_search_native || dpl_csound_native) xk_os_log("[search] a frame: car searches %.1f native, %.1f left to the old code; contact sounds %.1f native, %.1f left\n", (double)(dpl_search_n[0] - sn0[0]) / nf, (double)(dpl_search_n[1] - sn0[1]) / nf, (double)(dpl_csound_n[0] - sn0[2]) / nf, (double)(dpl_csound_n[1] - sn0[3]) / nf);
                        sn0[0] = dpl_search_n[0]; sn0[1] = dpl_search_n[1]; sn0[2] = dpl_csound_n[0]; sn0[3] = dpl_csound_n[1];
                    }
                }
                {   /* port (12-14): SETUP FAST's counters (MA-21); they count only with the switch on, so no line without it. [7] = VERIFY's differences */
                    extern int dpl_setup_fast __attribute__((weak)); extern uint32_t dpl_setup_n[9] __attribute__((weak));
                    static uint32_t u0[9];
                    if (&dpl_setup_fast && dpl_setup_n) {
                        uint32_t u[9], d[9], any = 0;
                        for (int i = 0; i < 9; ++i) { u[i] = dpl_setup_n[i]; d[i] = u[i] - u0[i]; u0[i] = u[i]; any |= d[i]; }
                        if (dpl_setup_fast || any)
                            xk_os_log("[setup fast] %s, a frame: params nothing to do %.1f, texture set %.1f, offset %.1f, detail %.1f (it had nothing to set %.1f), other shader %.1f; submit empty %.1f, ran %.1f\n",
                                      dpl_setup_fast == 2 ? "verify" : dpl_setup_fast ? "on" : "off", (double)d[0] / nf, (double)d[1] / nf, (double)d[2] / nf,
                                      (double)d[3] / nf, (double)d[8] / nf, (double)d[4] / nf, (double)d[5] / nf, (double)d[6] / nf);
                        if (d[7]) xk_os_log("[fail] setup fast (verify): %u differences in 5 s, %u since the start\n", d[7], u[7]);
                    }
                }
                {   /* port (12-14): MEMBER ROWS' counters (MA-22, dpl_member_rows.h's MR_N_*): taken, refused, runs, unknown objects, VERIFY: checked, differs, not compared. They count only with the switch on */
                    extern int dpl_member_rows __attribute__((weak)); extern uint32_t dpl_member_n[8] __attribute__((weak));
                    static uint32_t m0[7];
                    if (&dpl_member_rows && dpl_member_n) {
                        uint32_t m[7], d[7], any = 0;
                        for (int i = 0; i < 7; ++i) { m[i] = dpl_member_n[i]; d[i] = m[i] - m0[i]; m0[i] = m[i]; any |= d[i]; }
                        if (dpl_member_rows || any)
                            xk_os_log("[member rows] %s, a frame: taken %.1f, refused %.1f, runs %.1f, runs with an unknown object %.1f; VERIFY in 5 s: checked %u, differ %u, not compared %u\n",
                                      dpl_member_rows == 2 ? "verify" : dpl_member_rows ? "on" : "off", (double)d[0] / nf, (double)d[1] / nf, (double)d[2] / nf, (double)d[3] / nf, d[4], d[5], d[6]);
                        if (d[5]) xk_os_log("[fail] member rows (verify): %u differences in 5 s, %u since the start\n", d[5], m[5]);
                    }
                }
                if (&dpl_ssf_calls)
                    xk_os_log("[ssf] a frame: %.1f calls, %.1f empty, %.1f entries\n", (double)(s[0] - s0[0]) / nf,
                              (double)(s[1] - s0[1]) / nf, (double)(s[2] - s0[2]) / nf);
                if (&dpl_agents_par_runs && &dpl_agents_par)
                    xk_os_log("[agents par] %s: %u parallel walks, %u serial in 5 s\n", dpl_agents_par ? "on" : "off", g[0] - g0[0], g[1] - g0[1]);
                if (&dpl_vehpar_frames && &dpl_veh_par)
                    xk_os_log("[veh par] %s (jobs %d): %u frames, %u cars on parts, %u serial; flush jobs %u (%u real), draw jobs %u (%u real, %u records real) in 5 s\n",
                              dpl_veh_par ? "on" : "off", &dpl_veh_par_jobs ? dpl_veh_par_jobs : 0, v[0] - v0[0], v[1] - v0[1], v[2] - v0[2],
                              v[3] - v0[3], v[4] - v0[4], v[5] - v0[5], v[6] - v0[6], v[7] - v0[7]);
            }
            {   /* r309: M6's counters (decomp dpl_m6_ground.h: substeps, queries, hits, not ready, misses, ...) */
                extern uint32_t dpl_m6_stats[] __attribute__((weak));
                extern const char *const dpl_m6_stat_names[] __attribute__((weak));
                extern int dpl_m6_ground __attribute__((weak));
                static uint32_t m0[12];
                if (dpl_m6_stats && dpl_m6_stat_names) {
                    char t[300]; int k = 0;
                    for (unsigned i = 0; i < 12 && k < (int)sizeof t; ++i)
                        k += snprintf(t + k, sizeof t - k, "%s%s %u", i ? ", " : "", dpl_m6_stat_names[i], dpl_m6_stats[i] - m0[i]);
                    if (next_us && &dpl_m6_ground && dpl_m6_ground) xk_os_log("[m6] ground ahead %d: %s in 5 s\n", dpl_m6_ground, t);
                    memcpy(m0, dpl_m6_stats, sizeof m0);
                }
            }
            {   /* r304: the entity loop's counters */
                const uint32_t e[6] = { &dpl_entity_par_runs ? dpl_entity_par_runs : 0, &dpl_entity_par_serial ? dpl_entity_par_serial : 0,
                                        &dpl_entity_par_parted ? dpl_entity_par_parted : 0, &dpl_entity_par_chained ? dpl_entity_par_chained : 0,
                                        &dpl_entpar_fallbacks ? dpl_entpar_fallbacks : 0, &dpl_entity_par_fail ? dpl_entity_par_fail : 0 };
                if (next_us && &dpl_entity_par_runs && &dpl_entity_par)
                    xk_os_log("[entity par] %s: %u parallel loops, %u serial; %u entities on parts, %u in the join; %u fallbacks, %u failed in 5 s\n",
                              dpl_entity_par ? "on" : "off", e[0] - e0[0], e[1] - e0[1], e[2] - e0[2], e[3] - e0[3], e[4] - e0[4], e[5] - e0[5]);
                memcpy(e0, e, sizeof e0);
            }
            if (next_us) {   /* r329, the user 10-26 (333 of 365 MB in use?): the newlib heap's use and what the kernel has left */
                const struct mallinfo mi = mallinfo();
                SceKernelFreeMemorySizeInfo fm; memset(&fm, 0, sizeof fm); fm.size = sizeof fm;
                sceKernelGetFreeMemorySize(&fm);
                /* r379 (the coordinator 10-30): every timing states the clock - PSVshell can override the port's 444 */
                extern unsigned int _newlib_heap_size_user; extern unsigned long __malloc_max_sbrked_mem;   /* R480 (BA381): newlib's own peak */
                extern unsigned xgl_temp_peak, xgl_temp_limit;
                xk_os_log("[mem] peaks since the boot: newlib heap %u KB of %u KB; frame scratch %u KB a frame of %u KB\n", (unsigned)(__malloc_max_sbrked_mem >> 10),
                          _newlib_heap_size_user >> 10, xgl_temp_peak >> 10, xgl_temp_limit >> 10);
                xk_os_log("[mem] newlib heap %u KB taken of the 56 MB (%u KB in use); kernel free: user %u KB, cdram %u KB, phycont %u KB; "
                          "clock ARM %d MHz, bus %d, GPU %d, xbar %d\n",
                          (unsigned)(mi.arena >> 10), (unsigned)(mi.uordblks >> 10), (unsigned)(fm.size_user >> 10),
                          (unsigned)(fm.size_cdram >> 10), (unsigned)(fm.size_phycont >> 10), scePowerGetArmClockFrequency(),
                          scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency());
            }
            {   /* r313 (M4 F4a): the sky job's counters (dpl_f4_hle.c) */
                extern int dpl_f4_sky __attribute__((weak));
                extern unsigned dpl_f4_sky_worker __attribute__((weak));
                extern uint32_t dpl_f4_sky_points __attribute__((weak)), dpl_f4_sky_jobs __attribute__((weak)),
                    dpl_f4_sky_busy __attribute__((weak)), dpl_f4_sky_fails __attribute__((weak));
                extern uint64_t dpl_f4_sky_wait_us __attribute__((weak));
                extern uint64_t dpl_f4_sky_start_us __attribute__((weak)), dpl_f4_sky_run_us __attribute__((weak)),
                    dpl_f4_sky_occ_us __attribute__((weak));   /* r333 (M4 F4a v2): the job's window */
                static uint32_t k0[4]; static uint64_t w0, s0, r0, o0;
                if (&dpl_f4_sky_points && &dpl_f4_sky_jobs && &dpl_f4_sky_busy && &dpl_f4_sky_fails && &dpl_f4_sky_wait_us) {
                    const uint32_t k[4] = { dpl_f4_sky_points, dpl_f4_sky_jobs, dpl_f4_sky_busy, dpl_f4_sky_fails };
                    const uint64_t w = dpl_f4_sky_wait_us;
                    const uint64_t s = &dpl_f4_sky_start_us ? dpl_f4_sky_start_us : 0, r = &dpl_f4_sky_run_us ? dpl_f4_sky_run_us : 0,
                                   o = &dpl_f4_sky_occ_us ? dpl_f4_sky_occ_us : 0;
                    if (next_us && &dpl_f4_sky && dpl_f4_sky)
                        xk_os_log("[f4] sky job on (worker %u): %u occlusion calls, %u jobs, %u busy, %u fails, core 0 waited %llu us; "
                                  "job start %llu, body %llu, occlusion %llu us in 5 s\n",
                                  &dpl_f4_sky_worker ? dpl_f4_sky_worker : 0u, k[0] - k0[0], k[1] - k0[1], k[2] - k0[2], k[3] - k0[3],
                                  (unsigned long long)(w - w0), (unsigned long long)(s - s0), (unsigned long long)(r - r0),
                                  (unsigned long long)(o - o0));
                    memcpy(k0, k, sizeof k0); w0 = w; s0 = s; r0 = r; o0 = o;
                }
            }
            {   /* r312 (physics F1): VEHICLES OWN CORE's counters (dpl_vehloop_par_hle.c) */
                extern uint32_t dpl_vehjob_frames __attribute__((weak)), dpl_vehjob_aborts __attribute__((weak)),
                    dpl_vehjob_cars __attribute__((weak)), dpl_vehjob_jobs __attribute__((weak)),
                    dpl_vehjob_jobs_real __attribute__((weak)), dpl_vehjob_flskips __attribute__((weak));
                extern uint32_t dpl_vehjob_serial[4] __attribute__((weak));
                extern int dpl_veh_job __attribute__((weak)), dpl_vehjob_draws __attribute__((weak));
                static uint32_t j0[10];
                if (&dpl_vehjob_frames && dpl_vehjob_serial) {
                    const uint32_t j[10] = { dpl_vehjob_frames, dpl_vehjob_cars, dpl_vehjob_jobs, dpl_vehjob_jobs_real,
                                             dpl_vehjob_aborts, dpl_vehjob_flskips, dpl_vehjob_serial[0], dpl_vehjob_serial[1],
                                             dpl_vehjob_serial[2], dpl_vehjob_serial[3] };
                    if (next_us && &dpl_veh_job && dpl_veh_job)
                        xk_os_log("[veh job] on (draws %d): %u frames, %u cars, jobs %u (%u real), %u aborts, %u flushes not tried; "
                                  "serial frames: off/VEH PAR %u, list %u, car state %u, other %u in 5 s\n",
                                  &dpl_vehjob_draws ? dpl_vehjob_draws : 0, j[0] - j0[0], j[1] - j0[1], j[2] - j0[2], j[3] - j0[3],
                                  j[4] - j0[4], j[5] - j0[5], j[6] - j0[6], j[7] - j0[7], j[8] - j0[8], j[9] - j0[9]);
                    memcpy(j0, j, sizeof j0);
                }
                /* r333 (physics F1 counters): the job's window, ms a frame - [0] fork -> job start, [1] the job, [2] fork ->
                 * join, [3] the join's wait, [4] the join's work after the wait; [5] frames */
                extern uint64_t dpl_vehjob_us[6] __attribute__((weak));
                static uint64_t u0[6];
                if (dpl_vehjob_us) {
                    uint64_t u[6]; memcpy(u, dpl_vehjob_us, sizeof u);
                    const double fr = (double)(u[5] - u0[5]);
                    if (next_us && &dpl_veh_job && dpl_veh_job && fr > 0)
                        xk_os_log("[veh job] window, ms a frame: start %.2f, job %.2f, fork->join %.2f, join wait %.2f, join work %.2f (%u frames)\n",
                                  (double)(u[0] - u0[0]) / fr / 1000.0, (double)(u[1] - u0[1]) / fr / 1000.0, (double)(u[2] - u0[2]) / fr / 1000.0,
                                  (double)(u[3] - u0[3]) / fr / 1000.0, (double)(u[4] - u0[4]) / fr / 1000.0, (unsigned)fr);
                    memcpy(u0, u, sizeof u0);
                }
                /* r340 (physics F1 v4): the job's phases, ms a frame - [0] phase 1 (walks), [1] 2a, [2] 2b on the job, [3] / [4] 2b
                 * on helper 1 / 2; with VEHICLE JOB TIMING the join's split [5] flush placements, [6] flushes real, [7] draw
                 * placements, [8] draws real; [9] frames */
                extern uint64_t dpl_vehjob_us2[12] __attribute__((weak));   /* (P2 10-29: [10] / [11] the helpers' walks, below) */
                extern int dpl_vehjob_tsplit __attribute__((weak));
                static uint64_t p0[10];
                if (dpl_vehjob_us2) {
                    uint64_t q[10]; memcpy(q, dpl_vehjob_us2, sizeof q);
                    const double fr = (double)(q[9] - p0[9]);
                    if (next_us && &dpl_veh_job && dpl_veh_job && fr > 0) {
                        double m[9]; for (int i = 0; i < 9; ++i) m[i] = (double)(q[i] - p0[i]) / fr / 1000.0;
                        if (&dpl_vehjob_tsplit && dpl_vehjob_tsplit)
                            xk_os_log("[veh job] phases, ms a frame: walks %.2f, 2a %.2f, 2b job %.2f, 2b helper 1 %.2f / 2 %.2f; join: flush "
                                      "placements %.2f, flushes real %.2f, draw placements %.2f, draws real %.2f (%u frames)\n",
                                      m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], (unsigned)fr);
                        else
                            xk_os_log("[veh job] phases, ms a frame: walks %.2f, 2a %.2f, 2b job %.2f, 2b helper 1 %.2f / 2 %.2f (%u frames; "
                                      "VEHICLE JOB TIMING for the join's split)\n", m[0], m[1], m[2], m[3], m[4], (unsigned)fr);
                    }
                    memcpy(p0, q, sizeof p0);
                }
                /* recchain (10-29): VEHICLE JOB SPLIT FLUSHES - the flushes built in two halves and placed; lost: the whole
                 * flush for real (a half refused at its build, or not staged / not fitting the arena) */
                extern uint32_t dpl_vehjob_fsplits __attribute__((weak)), dpl_vehjob_fsplit_real __attribute__((weak)),
                    dpl_vehjob_fsplit_refused __attribute__((weak));
                extern int dpl_vehjob_fsplit __attribute__((weak));
                static uint32_t fs0[3];
                if (&dpl_vehjob_fsplits && &dpl_vehjob_fsplit_real && &dpl_vehjob_fsplit_refused) {
                    const uint32_t f[3] = { dpl_vehjob_fsplits, dpl_vehjob_fsplit_real, dpl_vehjob_fsplit_refused };
                    if (next_us && &dpl_veh_job && dpl_veh_job && &dpl_vehjob_fsplit && dpl_vehjob_fsplit)
                        xk_os_log("[veh job] split flushes: %u placed, %u lost (%u a half refused, %u not staged / not fitting) in 5 s\n",
                                  f[0] - fs0[0], f[1] - fs0[1], f[2] - fs0[2], (f[1] - fs0[1]) - (f[2] - fs0[2]));
                    memcpy(fs0, f, sizeof fs0);
                }
                /* P2 (10-29): VEHICLE JOB SPLIT WALKS - the frames whose cars walked over 2+ parts, and the helpers' walks
                 * (ms a frame; the job's own is the phases line's "walks") */
                extern uint32_t dpl_vehjob_walks __attribute__((weak));
                extern int dpl_vehjob_walksplit __attribute__((weak));
                static uint32_t wk0; static uint64_t hw0[2], hwf0;
                if (&dpl_vehjob_walks && dpl_vehjob_us2) {
                    const uint32_t wk = dpl_vehjob_walks;
                    const uint64_t hw[2] = { dpl_vehjob_us2[10], dpl_vehjob_us2[11] }, hwf = dpl_vehjob_us2[9];
                    const double fr = (double)(hwf - hwf0);
                    if (next_us && &dpl_veh_job && dpl_veh_job && &dpl_vehjob_walksplit && dpl_vehjob_walksplit && fr > 0)
                        xk_os_log("[veh job] split walks: %u of %u frames over 2+ parts; helper walks, ms a frame: 1 %.2f / 2 %.2f\n",
                                  wk - wk0, (unsigned)fr, (double)(hw[0] - hw0[0]) / fr / 1000.0, (double)(hw[1] - hw0[1]) / fr / 1000.0);
                    wk0 = wk; hw0[0] = hw[0]; hw0[1] = hw[1]; hwf0 = hwf;
                }
                /* P2 (10-30): VEHICLE JOB BALANCE - each worker's last share of 2b and of the walks (%), with VEHICLE JOB TIMING */
                extern int dpl_vehjob_balance __attribute__((weak));
                extern float dpl_vehjob_share[2][3] __attribute__((weak));
                extern int dpl_vehjob_tsplit __attribute__((weak));
                if (next_us && &dpl_veh_job && dpl_veh_job && &dpl_vehjob_balance && dpl_vehjob_share && &dpl_vehjob_tsplit && dpl_vehjob_tsplit)
                    xk_os_log("[veh job] balance %s: shares 2b w0 %.0f / w1 %.0f / w2 %.0f %%, walks w0 %.0f / w1 %.0f / w2 %.0f %%\n",
                              dpl_vehjob_balance ? "on" : "off", 100.0 * dpl_vehjob_share[0][0], 100.0 * dpl_vehjob_share[0][1],
                              100.0 * dpl_vehjob_share[0][2], 100.0 * dpl_vehjob_share[1][0], 100.0 * dpl_vehjob_share[1][1],
                              100.0 * dpl_vehjob_share[1][2]);
                /* P2 (10-30): VEHICLE JOB SERIAL ORDER - the vehicles' records numbered before the window's, with VEHICLE JOB TIMING */
                extern int dpl_vehjob_serorder __attribute__((weak));
                extern uint32_t dpl_vehjob_ser_over __attribute__((weak)), dpl_vehjob_ser_last __attribute__((weak));
                static uint32_t so0;
                if (next_us && &dpl_veh_job && dpl_veh_job && &dpl_vehjob_serorder && &dpl_vehjob_ser_over && &dpl_vehjob_ser_last &&
                    &dpl_vehjob_tsplit && dpl_vehjob_tsplit)
                    xk_os_log("[veh job] serial order %s: last frame's vehicle records %u, reservation overflows %u in 5 s\n",
                              dpl_vehjob_serorder ? "on" : "off", dpl_vehjob_ser_last, dpl_vehjob_ser_over - so0);
                if (&dpl_vehjob_ser_over) so0 = dpl_vehjob_ser_over;
                /* P2 (11-05): VEHICLE JOB LATE JOIN - the window line above is job, window, wait, join; here its guards, and core 0's waits on the
                 * cache lock while a worker holds it (what the host cannot see) */
                {   extern int dpl_vehjob_late __attribute__((weak));
                    extern uint32_t dpl_vehjob_sector_waits __attribute__((weak)), dpl_vehjob_free_waits __attribute__((weak)), dpl_vehjob_prop_waits __attribute__((weak)), dpl_vehjob_guard_joins __attribute__((weak)),
                        dpl_vehjob_notdone __attribute__((weak)), dpl_vehjob_over __attribute__((weak)), dpl_vehjob_late_unsafe __attribute__((weak)),
                        dpl_vehjob_late_fails __attribute__((weak)), dpl_vehjob_late_clears __attribute__((weak)), dpl_vehjob_lock_max_us __attribute__((weak)),
                        dpl_vehjob_mc_gets __attribute__((weak)), dpl_vehjob_mc_hits __attribute__((weak));
                    extern uint32_t dpl_vehjob_hold_max_us[2] __attribute__((weak));   /* P2 (11-26) D-LCSPIN */
                    extern uint32_t dpl_vehjob_st[8] __attribute__((weak));   /* P2 (11-26) VEHICLE JOB STEAL */
                    static uint32_t st0[8];
                    uint32_t st[8] = { 0 };
                    if (&dpl_vehjob_st) for (unsigned i_ = 0; i_ < 8u; ++i_) st[i_] = dpl_vehjob_st[i_] - st0[i_];
                    extern volatile uint32_t dpl_vehjob_lockwaits __attribute__((weak));
                    extern uint64_t dpl_vehjob_lock_us __attribute__((weak)), dpl_vehjob_guard_us __attribute__((weak));
                    static uint32_t lj[12]; static uint64_t lu0, gu0;
                    if (&dpl_vehjob_late && &dpl_vehjob_sector_waits && &dpl_vehjob_lock_us) {
                        const uint32_t l[12] = { dpl_vehjob_sector_waits, dpl_vehjob_free_waits, dpl_vehjob_guard_joins, dpl_vehjob_notdone, dpl_vehjob_over,
                                                 dpl_vehjob_late_unsafe, dpl_vehjob_late_fails, dpl_vehjob_late_clears, dpl_vehjob_lockwaits, dpl_vehjob_prop_waits, dpl_vehjob_mc_gets, dpl_vehjob_mc_hits };
                        if (next_us && &dpl_veh_job && dpl_veh_job && dpl_vehjob_late)
                            xk_os_log("[veh job] late join: sector waits %u, free waits %u, prop waits %u (%.2f ms), guard joins %u, jobs not done at the join %u, over budget %u, frames not in a race %u, "
                                      "second clears %u, fails %u; light cache lock waits %u, core 0's %.2f ms, longest %u us (longest hold a waiter saw: core 0 holding %u, a part %u us); matrix memo %u gets, %u hits in 5 s; steals: 2b running at %u of %u stealable joins, core 0 stole %u (overrun %u us), parts stole %u, skipped by the rule %u, never built %u, frames not stealable %u\n",
                                      l[0] - lj[0], l[1] - lj[1], l[9] - lj[9], (double)(dpl_vehjob_guard_us - gu0) / 1000.0, l[2] - lj[2], l[3] - lj[3], l[4] - lj[4], l[5] - lj[5], l[7] - lj[7], l[6] - lj[6], l[8] - lj[8],
                                      (double)(dpl_vehjob_lock_us - lu0) / 1000.0, (unsigned)dpl_vehjob_lock_max_us,
                                      &dpl_vehjob_hold_max_us ? (unsigned)dpl_vehjob_hold_max_us[0] : 0u, &dpl_vehjob_hold_max_us ? (unsigned)dpl_vehjob_hold_max_us[1] : 0u,
                                      l[10] - lj[10], l[11] - lj[11], st[1], st[0], st[2], st[5], st[4], st[3], st[6], st[7]);
                        if (next_us) { memcpy(lj, l, sizeof lj); lu0 = dpl_vehjob_lock_us; gu0 = dpl_vehjob_guard_us; dpl_vehjob_lock_max_us = 0; if (&dpl_vehjob_hold_max_us) dpl_vehjob_hold_max_us[0] = dpl_vehjob_hold_max_us[1] = 0;
                                     if (&dpl_vehjob_st) memcpy(st0, dpl_vehjob_st, sizeof st0); }
                    } }
                /* P2 (11-28): A3 VEHICLE JOB GUARD SITES - per site (kind @ the game caller's return address): waits, early joins, ms;
                 * C a chunk row, P the prop row, F a heap free, S a clock / state sync. The decomp formats and clears it each block. */
                {   extern int dpl_vehjob_gsites __attribute__((weak));
                    extern int dpl_vehjob_gs_line(char *buf, unsigned cap, unsigned max) __attribute__((weak));
                    if (next_us && &dpl_vehjob_gsites && &dpl_vehjob_gs_line) {
                        char gsb[640];
                        if (dpl_vehjob_gs_line(gsb, sizeof gsb, 8u)) xk_os_log("[veh job] guard sites in 5 s: %s\n", gsb);
                    } }
                /* P2 (11-30): T2.1 LAYOUT HITS - the joined frames in the block, their jobs, the jobs whose size and serial count repeat
                 * the previous frame's (misses by cause), job-list changes, frames fully hit (T2.1's p), the first miss in 16ths. */
                {   extern int dpl_t21_lhits __attribute__((weak));
                    extern int dpl_t21_lh_line(char *buf, unsigned cap) __attribute__((weak));
                    if (next_us && &dpl_t21_lhits && &dpl_t21_lh_line) {
                        char lhb[400];
                        if (dpl_t21_lh_line(lhb, sizeof lhb)) xk_os_log("[veh job] t2.1 layout hits in 5 s: %s\n", lhb);
                    } }
                /* PH-21 (Physics 12-15, ADD96 BA49): LOCK HOLD TIMER - the light cache lock's holds by part, with DECOMP TIMERS on: per part
                 * the holds, the clock reads, the holds >= 1 ms and how many were preempted, the longest hold's wall vs its thread's run clock
                 * and preemption counts; and F3 (BA54): the light rows' corner cells whose table entry names a slot holding another cell (STALE).
                 * The decomp's reader (dpl_vehjob_lt_line) prints nothing while DECOMP TIMERS is off. */
                {   extern int dpl_vehjob_locktimer __attribute__((weak));
                    extern int dpl_vehjob_lt_line(char *buf, unsigned cap) __attribute__((weak));
                    if (next_us && &dpl_vehjob_locktimer && &dpl_vehjob_lt_line) {
                        char ltb[1024];
                        if (dpl_vehjob_lt_line(ltb, sizeof ltb)) xk_os_log("[veh job] light cache lock holds in 5 s: %s\n", ltb);
                    } }
                /* PH-23 (Physics 12-15, ADD96 BA54): LIGHT CACHE SPLIT's counts - the job's light rows (all cells cached, split: filled outside
                 * the lock and inserted, refilled under the lock after a move) and core 0's light moves under the lock. Nothing while it is off. */
                {   extern int dpl_vehjob_lcsplit __attribute__((weak));
                    extern int dpl_vehjob_lcs_line(char *buf, unsigned cap) __attribute__((weak));
                    if (next_us && &dpl_vehjob_lcsplit && &dpl_vehjob_lcs_line) {
                        char lcb[512];
                        if (dpl_vehjob_lcs_line(lcb, sizeof lcb)) xk_os_log("[veh job] light cache split in 5 s: %s\n", lcb);
                    } }
                /* PH-27 (Physics 12-16, ADD96 BA98 / BA112): LIGHT CACHE PRIVATE's counts - fork copies, private builds (rebased), flushes; the
                 * job's private rows, helpers' rows on the shared cache; fills (core 0, job); windows locked after a failed check
                 * (header word into E, a link outside E', overlaps); put back; the block. Nothing while it is off. */
                {   extern int dpl_vehjob_lcpriv __attribute__((weak));
                    extern int dpl_vehjob_lcp_line(char *buf, unsigned cap) __attribute__((weak));
                    if (next_us && &dpl_vehjob_lcpriv && &dpl_vehjob_lcp_line) {
                        char lpb[512];
                        if (dpl_vehjob_lcp_line(lpb, sizeof lpb)) xk_os_log("[veh job] light cache private in 5 s: %s\n", lpb);
                    } }
                /* M4 (12-24, ADD96 BA416 / BA423): NEAR CARS IN THE CAR JOB - frames by outcome, bails with the last address, CHECK's mismatches, times */
                {   extern int dpl_nearjob_line(char *buf, unsigned cap);
                    if (next_us) {
                        char njb[800];
                        if (dpl_nearjob_line(njb, sizeof njb)) xk_os_log("[near cars] in 5 s: %s\n", njb);
                    } }
                /* P2 (11-07): VEHICLE JOB JOIN AT FRAME START - the joins made at the frame start, and those left to the sort (AI ONE TICK LATE's
                 * thread made, or the tick's worker jobs installed) */
                {   extern int dpl_vehjob_late_fs __attribute__((weak));
                    extern uint32_t dpl_vehjob_fs_joins __attribute__((weak)), dpl_vehjob_fs_held __attribute__((weak));
                    static uint32_t fj0, fh0;
                    if (&dpl_vehjob_late_fs && &dpl_vehjob_fs_joins && &dpl_vehjob_fs_held) {
                        if (next_us && &dpl_veh_job && dpl_veh_job && dpl_vehjob_late_fs)
                            xk_os_log("[veh job] join at frame start: %u joins there, %u left to the sort in 5 s\n", dpl_vehjob_fs_joins - fj0, dpl_vehjob_fs_held - fh0);
                        if (next_us) { fj0 = dpl_vehjob_fs_joins; fh0 = dpl_vehjob_fs_held; }
                    } }
                {   /* P2 (11-10): why the vehicle job's jobs ran for real at the join (dpl_vehloop_par_hle.c: counters; the join-work screen's step 1) */
                    extern int dpl_vehjob_refusals_fmt(char *out, unsigned cap) __attribute__((weak));
                    if (dpl_vehjob_refusals_fmt && next_us && &dpl_veh_job && dpl_veh_job) { char rb[768]; if (dpl_vehjob_refusals_fmt(rb, sizeof rb) > 0) xk_os_log("%s\n", rb); }
                }
                {   /* P2 (11-17): 2b BY CLASS - the vehicle job's 2b per part by job class, with VEHICLE JOB TIMING only (dpl_vehloop_par_hle.c: 0 otherwise) */
                    extern int dpl_vehjob_classes_fmt(char *out, unsigned cap) __attribute__((weak));
                    if (dpl_vehjob_classes_fmt && next_us && &dpl_veh_job && dpl_veh_job) { char cb[512]; if (dpl_vehjob_classes_fmt(cb, sizeof cb) > 0) xk_os_log("%s\n", cb); }
                }
                /* P2 (10-30): VEHICLE JOB PLACE AHEAD - the join's byte copy on the parts, with VEHICLE JOB TIMING */
                extern int dpl_vehjob_placeahead __attribute__((weak));
                extern uint32_t dpl_vehjob_pa_frames __attribute__((weak)), dpl_vehjob_pa_refused __attribute__((weak)),
                    dpl_vehjob_pa_jobs __attribute__((weak)), dpl_vehjob_pa_res __attribute__((weak)), dpl_vehjob_pa_used __attribute__((weak));
                extern uint32_t dpl_radd_part_ahead_full __attribute__((weak)), dpl_vehjob_pa_full __attribute__((weak)), dpl_vehjob_pa_void __attribute__((weak));
                static uint32_t pf0, pr0, pj0, pm0, pz0, pv0;
                extern int dpl_vehjob_span __attribute__((weak));   /* (declared at file scope only further down) */
                if (next_us && &dpl_veh_job && dpl_veh_job && &dpl_vehjob_placeahead && dpl_vehjob_placeahead && &dpl_vehjob_pa_frames &&
                    &dpl_vehjob_pa_refused && &dpl_vehjob_pa_jobs && &dpl_vehjob_pa_res && &dpl_vehjob_pa_used && &dpl_radd_part_ahead_full &&
                    &dpl_vehjob_pa_full && &dpl_vehjob_pa_void &&
                    ((&dpl_vehjob_tsplit && dpl_vehjob_tsplit) || (&dpl_vehjob_span && dpl_vehjob_span)))   /* Physics 12-12: SPAN BUILD's own line */
                    xk_os_log("[veh job] place ahead: frames %u, refused %u, jobs ahead %u, jobs past the span %u, arena full at the join %u, voided %u in 5 s; last span %u KB, used %u KB\n",
                              dpl_vehjob_pa_frames - pf0, dpl_vehjob_pa_refused - pr0, dpl_vehjob_pa_jobs - pj0,
                              dpl_radd_part_ahead_full - pm0, dpl_vehjob_pa_full - pz0, dpl_vehjob_pa_void - pv0, dpl_vehjob_pa_res >> 10, dpl_vehjob_pa_used >> 10);
                if (&dpl_vehjob_pa_frames && &dpl_vehjob_pa_refused && &dpl_vehjob_pa_jobs && &dpl_radd_part_ahead_full && &dpl_vehjob_pa_full && &dpl_vehjob_pa_void) {
                    pf0 = dpl_vehjob_pa_frames; pr0 = dpl_vehjob_pa_refused; pj0 = dpl_vehjob_pa_jobs; pm0 = dpl_radd_part_ahead_full; pz0 = dpl_vehjob_pa_full; pv0 = dpl_vehjob_pa_void;
                }
                {   /* P2 (11-11, A8): PLACE ON WORKER - the parts' share and the join's serial compares (misses = the fallback, not a fault) */
                    extern int dpl_vehjob_placeworker __attribute__((weak));   /* (declared at file scope only further down) */
                    extern uint32_t dpl_vehjob_pw_jobs __attribute__((weak)), dpl_vehjob_pw_ser __attribute__((weak)), dpl_vehjob_pw_undone __attribute__((weak)),
                        dpl_vehjob_pw_full __attribute__((weak)), dpl_radd_part_pw_hits __attribute__((weak)), dpl_radd_part_pw_misses __attribute__((weak));
                    static uint32_t wj0, ws0, wu0, wf0, wh0, wm0;
                    if (&dpl_vehjob_pw_jobs && &dpl_vehjob_pw_ser && &dpl_vehjob_pw_undone && &dpl_vehjob_pw_full && &dpl_radd_part_pw_hits && &dpl_radd_part_pw_misses) {
                        if (next_us && &dpl_veh_job && dpl_veh_job && &dpl_vehjob_placeahead && dpl_vehjob_placeahead && &dpl_vehjob_placeworker && dpl_vehjob_placeworker)
                            xk_os_log("[veh job] place on worker: jobs %u words / %u serials on the parts, serial compares %u equal / %u not (rewritten at the join), %u put back, %u log full in 5 s\n",
                                      dpl_vehjob_pw_jobs - wj0, dpl_vehjob_pw_ser - ws0, dpl_radd_part_pw_hits - wh0, dpl_radd_part_pw_misses - wm0,
                                      dpl_vehjob_pw_undone - wu0, dpl_vehjob_pw_full - wf0);
                        wj0 = dpl_vehjob_pw_jobs; ws0 = dpl_vehjob_pw_ser; wu0 = dpl_vehjob_pw_undone; wf0 = dpl_vehjob_pw_full; wh0 = dpl_radd_part_pw_hits; wm0 = dpl_radd_part_pw_misses;
                    }
                }
                {   /* P2 (11-17): REBASE HOLE SKIP - prepares that skipped the vehicle job's holes, lists not used, the last prepare's holes */
                    extern uint32_t dpl_offload_hole_skip __attribute__((weak)), dpl_offload_hole_bytes __attribute__((weak)), dpl_offload_hole_n __attribute__((weak)),
                        dpl_offload_hole_preps __attribute__((weak)), dpl_offload_hole_dropped __attribute__((weak));
                    static uint32_t hp0, hd0;
                    if (&dpl_offload_hole_skip && &dpl_offload_hole_bytes && &dpl_offload_hole_n && &dpl_offload_hole_preps && &dpl_offload_hole_dropped) {
                        if (next_us && dpl_offload_hole_skip)
                            xk_os_log("[veh job] hole skip: %u prepares skipped holes, %u lists not used in 5 s; last prepare %u holes, %u KB skipped\n",
                                      dpl_offload_hole_preps - hp0, dpl_offload_hole_dropped - hd0, dpl_offload_hole_n, dpl_offload_hole_bytes >> 10);
                        if (next_us) { hp0 = dpl_offload_hole_preps; hd0 = dpl_offload_hole_dropped; }
                    }
                }
            }
            {   /* r333 (physics L2 counters): SPAWN RING FOLLOWS DENSITY - calls > 0 with runs 0 = the density did not reach it */
                extern int dpl_traffic_ring __attribute__((weak));
                extern uint32_t dpl_traffic_ring_calls __attribute__((weak)), dpl_traffic_ring_runs __attribute__((weak));
                extern float dpl_traffic_ring_last[3] __attribute__((weak));
                static uint32_t c0, r0;
                if (&dpl_traffic_ring_calls && &dpl_traffic_ring_runs) {
                    const uint32_t c = dpl_traffic_ring_calls, r = dpl_traffic_ring_runs;
                    if (next_us && &dpl_traffic_ring && dpl_traffic_ring)
                        xk_os_log("[ring] spawn ring: %u queries, %u with the scaled ring in 5 s; last radii %.0f / %.0f (scale %.2f)\n",
                                  c - c0, r - r0, dpl_traffic_ring_last ? (double)dpl_traffic_ring_last[0] : 0.0,
                                  dpl_traffic_ring_last ? (double)dpl_traffic_ring_last[1] : 0.0,
                                  dpl_traffic_ring_last ? (double)dpl_traffic_ring_last[2] : 0.0);
                    c0 = c; r0 = r;
                }
            }
            {   /* r311: M7's AI one tick late (dpl_m7.c: the driver's counters, the AI thread's and core 0's times) */
                extern void dpl_m7_report(double fr) __attribute__((weak));
                if (next_us && dpl_m7_report) dpl_m7_report((double)nf);
            }
            {   /* r356: switch_check every 5 s, and LIGHT SLOTS' state (coordinator 10-29) */
                extern void dpl_menu_switch_check_5s(void);
                if (next_us) dpl_menu_switch_check_5s();
            }
            {   /* r354: the pad reads (vita/xk_os_vita_dpl.c xk_os_pad_poll): XInputGetState calls a frame, real reads, their ms */
                extern uint32_t dpl_pad_calls, dpl_pad_reads; extern uint64_t dpl_pad_read_us; extern int dpl_pad_hold;
                static uint32_t c0, r0; static uint64_t u0;
                const uint32_t c = dpl_pad_calls, r = dpl_pad_reads; const uint64_t u = dpl_pad_read_us;
                if (next_us && nf > 0)
                    xk_os_log("[pad] calls a frame %.1f, reads %.1f, %.3f ms a frame reading (%.1f us a read); hold %s\n",
                              (c - c0) / (double)nf, (r - r0) / (double)nf, (double)(u - u0) / (double)nf / 1000.0,
                              r - r0 ? (double)(u - u0) / (double)(r - r0) : 0.0, dpl_pad_hold ? "16.7 ms" : "4 ms");
                c0 = c; r0 = r; u0 = u;
            }
            {   /* R454 (Port 11-21, coordinator + Physics): the GAME CLOCK, read only, every 5 s, to class a block day / night
                   TOGETHER with the [render] flag 0x3E0048 line (SHADOWS BLOB / OFF hold that flag and the env byte too; only
                   TIME OF DAY writes the clock). Not a night rule by itself: hour -> night is not one threshold. */
                const uint32_t cm = X_M32(0x339BC4u);
                if (next_us && nf > 0 && cm >= 0x80000000u && cm < 0x84000000u)
                    xk_os_log("[menu] clock %u:%02u (q%u), env night %u\n", (unsigned)X_M32(cm + 0x108u),
                              (unsigned)X_M32(cm + 0x10Cu), (unsigned)X_M32(cm + 0x104u), (unsigned)X_M8(cm + 0x24F8u));
            }
            {   /* M4 FX TYPED (10-29): the effects step 0x11DAB0, typed row probes + the off copy's entry, every 5 s */
                extern uint32_t dpl_fxt_timing __attribute__((weak)); extern int dpl_fxt_typed __attribute__((weak));
                extern uint64_t dpl_fxt_typed_us[1] __attribute__((weak)), dpl_fxt_11dab0_total_us __attribute__((weak));
                extern uint32_t dpl_fxt_typed_n[1] __attribute__((weak)), dpl_fxt_11dab0_calls __attribute__((weak));
                if (next_us && nf > 0 && &dpl_fxt_timing && dpl_fxt_timing && dpl_fxt_typed_us && &dpl_fxt_11dab0_total_us) {
                    const uint64_t us = dpl_fxt_typed_us[0] + dpl_fxt_11dab0_total_us;
                    const uint32_t n = dpl_fxt_typed_n[0] + dpl_fxt_11dab0_calls;
                    xk_os_log("[fxt] effects step (typed %s): %.3f ms a frame, %.1f calls a frame\n",
                              dpl_fxt_typed ? "on" : "off", us / 1000.0 / (double)nf, (double)n / (double)nf);
                    dpl_fxt_typed_us[0] = 0; dpl_fxt_11dab0_total_us = 0; dpl_fxt_typed_n[0] = 0; dpl_fxt_11dab0_calls = 0;
                }
            }
            {   /* M4 (10-29): WORLD UPDATE TIMER - the world update 0xBD780 by call site (decomp dpl_bd780_hle.c) */
                extern uint32_t dpl_bd780_timing __attribute__((weak));
                extern int dpl_bd780_report(char *buf, size_t size, uint32_t frames) __attribute__((weak));
                if (next_us && dpl_bd780_report && &dpl_bd780_timing && dpl_bd780_timing) {
                    char line[512];
                    if (dpl_bd780_report(line, sizeof line, (uint32_t)nf) > 0) xk_os_log("%s\n", line);
                }
            }
            {   /* r338 (dpl_jobs.c): the job handoffs (joins ready / spun / slept), the priorities */
                extern void dpl_jobs_report(double fr) __attribute__((weak));
                if (next_us && dpl_jobs_report) dpl_jobs_report((double)nf);
            }
            {   /* r331 (recchain tick2w v3): LIGHT SLOTS ON A WORKER / PHYSICS ONE TICK LATE (dpl/dpl_tick2w_port.c) */
                extern void dpl_tick2w_report(double fr) __attribute__((weak));
                if (next_us && dpl_tick2w_report) dpl_tick2w_report((double)nf);
            }
            {   /* R450 (port, 11-17): N14 MATRICES ON RENDER THREAD - the decomp's [n14] line (dpl_n14_line: captures, hits and late
                 * marks in these 5 s, then since boot stale / foreign / overlap / evictions / capfail - stale, foreign and overlap must
                 * stay 0) and the port's half after the bar (xd3d_dpl.inc xd3d_n14_n, in these 5 s: token uploads, of them deferred and
                 * made values in place at the upload; copies made values since - the deferral off at a draw, for room, a partial
                 * write; tokens the records' evaluations ran; the most copies live since boot). While the switch is on, or once
                 * anything was captured or counted. Read relaxed: the passes' threads and the render thread write them.
                 * R450 fix (review L1): then the live pending pairs a handler did not take, since boot (must stay 0) */
                extern int dpl_matdefer __attribute__((weak));
                extern uint32_t dpl_n14_marks_written __attribute__((weak)), dpl_n14_stale __attribute__((weak)),
                                dpl_n14_foreign __attribute__((weak)), dpl_n14_overlap __attribute__((weak));
                extern int dpl_n14_line(char *out, unsigned cap) __attribute__((weak));
                extern uint32_t xd3d_n14_n[11] __attribute__((weak));   /* xd3d.h XD3D_N14_NCOUNT = 11 (xd3d_dpl.inc asserts it) */
                static uint32_t q0[11];
                if (dpl_n14_line && &dpl_matdefer && &dpl_n14_marks_written && &dpl_n14_stale && &dpl_n14_foreign && &dpl_n14_overlap) {
                    char line[320];
                    const int ln = dpl_n14_line(line, sizeof line);   /* every 5 s, printed or not: its "in 5 s" counts restart here */
                    uint32_t q[11] = { 0 };
                    if (xd3d_n14_n) for (unsigned k = 0; k < 11u; ++k) q[k] = __atomic_load_n(&xd3d_n14_n[k], __ATOMIC_RELAXED);
                    const int any = dpl_matdefer || __atomic_load_n(&dpl_n14_marks_written, __ATOMIC_RELAXED)
                                    || __atomic_load_n(&dpl_n14_stale, __ATOMIC_RELAXED) || __atomic_load_n(&dpl_n14_foreign, __ATOMIC_RELAXED)
                                    || __atomic_load_n(&dpl_n14_overlap, __ATOMIC_RELAXED) || q[0] != q0[0] || q[6] != q0[6] || q[10];
                    if (next_us && ln > 0 && any)
                        xk_os_log("%s | port in 5 s: tokens %u (deferred %u, in place %u), made values later: %u copies (deferral off) "
                                  "%u (room) %u partial rows; evaluated %u (%u switched FPSCR, render-side mode %08X); copies live at most %u; "
                                  "pending pairs not taken %u since boot\n",
                                  line, q[0] - q0[0], q[1] - q0[1], q[2] - q0[2], q[3] - q0[3], q[4] - q0[4], q[5] - q0[5], q[6] - q0[6],
                                  q[8] - q0[8], q[9], q[7], q[10]);
                    memcpy(q0, q, sizeof q0);
                }
            }
            memcpy(s0, s, sizeof s0); memcpy(g0, g, sizeof g0); memcpy(v0, v, sizeof v0);
            f_last = frames;
            next_us = now + 5000000u;
        }
    }
    if (!g_world_light && g_light_glow && !g_tod && !dpl_rain_live && !(dpl_pic_live & 5)) return;
    const uint32_t mgr = X_M32(0x339BC4u);
    if (mgr < 0x80000000u || mgr >= 0x84000000u) return;
    if (g_tod) {
        const uint32_t hour = 3u * (uint32_t)(g_tod - 1);
        const float secs = (float)hour * 3600.0f;
        uint32_t u; memcpy(&u, &secs, 4);
        X_W32(mgr + 0x110u) = u; X_W32(mgr + 0x108u) = hour; X_W32(mgr + 0x10Cu) = 0u;
        X_W32(mgr + 0x104u) = hour / 6u;          /* the quarter of the day (the coordinator: SetTime 0xB6A80 sets it too) */
    }
    const uint32_t e = mgr + 0x22D0u;                /* the applied environment */
    const float n = env_night(e);
    const int nl = dpl_pic_live & 4 && (unsigned)dpl_night_light < 5u ? dpl_night_light : 2;   /* port (12-26) NIGHT LIGHT */
    const float f = 1.0f + (k_night_f[nl] - 1.0f) * n;   /* 1 at GAME and by day */
    dpl_night_mid = k_night_t[nl] * n;
    if (dpl_rain_live) {                             /* gxm97 RAIN: absolute values between a day and a night set, by the game's own night factor (+0x210, 0..1; not written here):
                                                      * grey ambient, a weak sun, a grey FOG_COLOUR (+0x100; the overcast sky takes it too), FOG_FARDISTANCE (+0xF8) nearer than its 800 */
#define RAIN_MIX(d, k) ((d) + ((k) - (d)) * n)
        /* port (12-26): with MOVIE LIGHT another day set, between the overcast one and the movies': a warmer, stronger sun, a brighter sky and haze (they share the fog's colour); the night's is the same */
        static const float am_[4][3] = { { 0.56f, 0.58f, 0.62f }, { 0.50f, 0.51f, 0.54f }, { 0.50f, 0.51f, 0.55f }, { 0.34f, 0.34f, 0.31f } },   /* [day, day with MOVIE LIGHT: rain, snow, night] */
                           su_[4][3] = { { 0.20f, 0.21f, 0.22f }, { 0.46f, 0.42f, 0.36f }, { 0.62f, 0.55f, 0.46f }, { 0.07f, 0.10f, 0.12f } },
                           fo_[4][3] = { { 0.56f, 0.58f, 0.61f }, { 0.62f, 0.66f, 0.70f }, { 0.72f, 0.77f, 0.82f }, { 0.085f, 0.085f, 0.095f } };
        const unsigned w = !dpl_movie_live ? 0u : dpl_rain_live == 2 ? 2u : 1u;
        const float *const am[2] = { am_[w], am_[3] }, *const su[2] = { su_[w], su_[3] }, *const fo[2] = { fo_[w], fo_[3] };
        if (w) dpl_movie_k = 1.0f - n;
        env_f4(e + 0xA0u, RAIN_MIX(am[0][0], am[1][0]) * f, RAIN_MIX(am[0][1], am[1][1]) * f, RAIN_MIX(am[0][2], am[1][2]) * f, 1.0f);
        env_f4(e + 0xE0u, RAIN_MIX(su[0][0], su[1][0]) * f, RAIN_MIX(su[0][1], su[1][1]) * f, RAIN_MIX(su[0][2], su[1][2]) * f, 1.0f);
        {   /* gxm110: the light on level ground at night over the light now, for the snow (rain.inc snow_mul): 1.3 x ambient (the ground programs' own rise for a face that looks up)
             * + the sun x how high it stands (LIGHT_DIRECTION +0xD0, y down), weighed by the snow's colour. Exactly 1 at n = 1 */
            static const float col[3] = { 1.38f, 1.46f, 1.60f };
            float y, a = 0.0f, b = 0.0f; const uint32_t yu = X_M32(e + 0xD4u); memcpy(&y, &yu, 4);
            y = y < 0.0f ? y > -1.0f ? -y : 1.0f : 0.0f;
            for (int i = 0; i < 3; ++i) { a += col[i] * (1.3f * am[1][i] + su[1][i] * y); b += col[i] * (1.3f * RAIN_MIX(am[0][i], am[1][i]) + RAIN_MIX(su[0][i], su[1][i]) * y); }
            dpl_snow_dim = n < 1.0f ? a / b : 1.0f;      /* (without NIGHT LIGHT's factor: that one the snow is to follow) */
            if (w && n < 1.0f) dpl_snow_dim *= 1.0f - 0.14f * (1.0f - n);   /* port (12-26): MOVIE LIGHT's curve lifts that brightness by as much */
        }
        env_f4(e + 0x100u, RAIN_MIX(fo[0][0], fo[1][0]) * f, RAIN_MIX(fo[0][1], fo[1][1]) * f, RAIN_MIX(fo[0][2], fo[1][2]) * f, 1.0f);
        const float far_ = RAIN_MIX(w ? 600.0f : 450.0f, 550.0f); uint32_t fu; memcpy(&fu, &far_, 4); X_W32(e + 0xF8u) = fu;
#undef RAIN_MIX
    } else if (dpl_movie_live) {                     /* port (12-26) MOVIE LIGHT */
        movie_env(e, n, f, 1);
    } else if (g_world_light == 1) {                 /* FLAT: ambient only (LIGHT_AMBIENT_COLOUR +0xA0, DIRECTIONAL +0xE0) */
        env_f4(e + 0xA0u, 0.8f * f, 0.8f * f, 0.8f * f, 1.0f);
        env_f4(e + 0xE0u, 0.0f, 0.0f, 0.0f, 1.0f);
    } else if (g_world_light == 2) {                 /* SOFT: grey ambient and a grey directional light */
        /* r270: the direction (+0xD0) is the game's again - the r269 device frames (18:32, SOFT with shadows off) had
         * the whole 3D world as huge flat-coloured triangles (FLAT, which leaves +0xD0 alone, was clean): a vector
         * straight down, w 0, breaks something built from it */
        env_f4(e + 0xA0u, 0.6f * f, 0.6f * f, 0.6f * f, 1.0f);
        env_f4(e + 0xE0u, 0.4f * f, 0.4f * f, 0.4f * f, 1.0f);
    } else if (f != 1.0f) movie_env(e, n, f, 0);      /* port (12-26) NIGHT LIGHT alone */
    if (!g_light_glow) X_W8(e + 0x238u) = 0u;                             /* ENABLE_LIGHT_GLOW */
}
/* the game's no-shadow mode (decomp, static): [0x3E0048] = 1 makes 0x25AB30 clear renderer+0x9E0, so the pass loop
 * skips the shadow volume pass (bin 0x20) and the shadowed pass (bin 0x21), and 0x25E670 / 0x25EEC0 return at
 * once. It sits in a load-time settings block a loader fills through a pointer (a level load may rewrite it): held
 * every frame while off; switched back on, the value it had before is put back. */
/* Shadow modes FULL / BLOB ONLY / OFF. The volume and shadowed passes go with [0x3E0048] (above); the cheap blob under
 * each car (0x231E00 -> 0x231050 -> the world-effects list [0x339AB8], at most 16, two batched draws a frame) never reads
 * it, so OFF also needs the blob flag VEHICLE_BLOB_SHADOW off - and the environment manager republishes that byte every
 * frame from its time-of-day keyframes, so it is overridden in its getter 0x957A0 (decomp row DplBlobShadowFlag:
 * dpl_blob_shadow_mode -1 = the game's byte, 0 / 1 forced). */
extern int dpl_blob_shadow_mode __attribute__((weak));
static const char *const k_shadow_l[] = { "FULL", "BLOB ONLY", "OFF" };
static uint32_t g_shadow_saved;
static int g_shadow_held;
static int g_shadow_row;            /* the row's value; RAIN holds FULL at BLOB ONLY (gxm97) */
static void ap_shadows(int v, int changed)
{
    (void)changed;
    g_shadow_row = v;
    if (!v && dpl_rain_live) v = 1;
    if (v) {
        if (!g_shadow_held) { g_shadow_saved = X_M32(0x3E0048u); g_shadow_held = 1; }
        X_W32(0x3E0048u) = 1;
    } else if (g_shadow_held) { X_W32(0x3E0048u) = g_shadow_saved; g_shadow_held = 0; }
    if (&dpl_blob_shadow_mode) dpl_blob_shadow_mode = v == 0 ? -1 : v == 1 ? 1 : 0;
}
/* R457 (the Port, 11-22): FAST SHADOWS - decomp/results/fast_shadows_1121: with SHADOWS FULL the shadowed pass's
 * re-light walk (0x24AFCB, 24B2D6..24B2F4) is skipped and one GPU quad (xd3d_r_shadow_quad, the render) darkens
 * the stencil's shadow by one constant K: a cheaper look, not FULL's per-surface re-light. Material's switch
 * dpl_fast_shadows (shared decomp, int, initializer 0 = this row's default) and the GPU's capability dpl_render_shq
 * (the render, int, 1 when the quad record is there): both weak here. No capability or no switch: the row is hidden
 * and never applied (the hook checks the capability too). BLOB ONLY / OFF / night: no volume records, the game
 * skips the whole block itself (no quad), so the global may stay 1: the row is drawn grey (row_idle) but keeps
 * its value. A separate row, so saved SHADOWS indices do not shift. SAVED; no rtrig key; A/B ROW OFF / ON. */
extern int dpl_fast_shadows __attribute__((weak));
extern int dpl_render_shq __attribute__((weak));
static int have_fastshadow(void) { return &dpl_fast_shadows != NULL && &dpl_render_shq != NULL && dpl_render_shq != 0; }
static void ap_fastshadow(int v, int changed)
{
    dpl_fast_shadows = v != 0;
    if (changed && v && g_shadow_held) MLOG("fastshadow: on, but SHADOWS is not FULL: not active until SHADOWS FULL\n");
}
/* R459 (material 11-26, decomp/results/shadow_classes_build_1126): BUILDING SHADOWS / CAR SHADOWS - NOT EXACT picture
 * options, defaults = today. dpl_shadow_buildings (shared decomp, int, initializer 1 = ON = this row's default): with 0 a
 * world caster's shadow volume is not built (0x25E670 takes its own night return for it). dpl_vehicle_shadow_mode (the
 * decomp row DplVehicleShadowFlag, initializer -1 = the game's byte = ALL = this row's default; 0 = OFF: the game's own
 * VEHICLE_SHADOW off, the drivers' volumes too). Both act only with SHADOWS FULL (BLOB ONLY / OFF set [0x3E0048]: no
 * volume is built at all): drawn grey there (row_idle) but settable. FAST SHADOWS does not grey them. With both OFF
 * the frame skips its shadow passes itself, without the night flag. Weak: no symbol, the row is hidden. SAVED; no
 * rtrig key. */
extern int dpl_shadow_buildings __attribute__((weak));
extern int dpl_vehicle_shadow_mode __attribute__((weak));
static const char *const k_carshadow_l[] = { "ALL", "OFF", "PLAYER ONLY" };   /* R460 (material 11-27): PLAYER ONLY = index 2 */
static int have_bldshadow(void) { return &dpl_shadow_buildings != NULL; }
static int have_carshadow(void) { return &dpl_vehicle_shadow_mode != NULL; }
static void ap_bldshadow(int v, int changed)
{
    dpl_shadow_buildings = v != 0;
    if (changed && !v && g_shadow_held) MLOG("bldshadow: off, but SHADOWS is not FULL: no volume shadows now anyway\n");
}
static void ap_carshadow(int v, int changed)
{
    dpl_vehicle_shadow_mode = v == 2 ? 2 : v - 1;   /* ALL -1 (the game's byte), OFF 0, PLAYER ONLY 2 (R460; switch_check map 5) */
    if (changed && v && g_shadow_held) MLOG("carshadow: %s, but SHADOWS is not FULL: no volume shadows now anyway\n", k_carshadow_l[v]);
}
/* R458 (the Port, 11-27): SHADOW DISTANCE - decomp/results/forward_sd_1125 (Material, shadow_distance_build_1122 v2): a
 * shadow volume record (0x25E670, bin 20h: cars and world chunks) is not added when its caster lies wholly beyond S =
 * 60 / 45 / 30 from the view's camera; the player's car never. NOT EXACT, a user option. Material's switch dpl_shadow_dist
 * (shared decomp, int, initializer 0 = this row's default FULL: no k_boot_apply / k_dflt_moves entry), read at each
 * 0x25E570 add (the typed row) and each native volume record (the radd). Volume records exist only with SHADOWS FULL in
 * daylight; FAST SHADOWS is a form of FULL here. With SHADOWS BLOB ONLY / OFF the row is drawn grey (row_idle) and keeps
 * its value. SAVED; no rtrig key; no A/B ROW entry (the coordinator 11-27, Q3 / Q4). */
extern int dpl_shadow_dist __attribute__((weak));
static const char *const k_sdist_l[] = { "FULL", "60", "45", "30" };
static int have_shadowdist(void) { return &dpl_shadow_dist != NULL; }
static void ap_shadowdist(int v, int changed)
{
    dpl_shadow_dist = v < 0 ? 0 : v > 3 ? 3 : v;
    if (changed && v && g_shadow_held)
        MLOG("shadowdist: %s, but SHADOWS is not FULL: not active until SHADOWS FULL\n", k_sdist_l[v & 3]);
}
/* r272 (the user: SHADOWS OFF still showed the shadows; the 5 s line had [0x3E0048] = 0 all session): the hold the
 * note above promises was never made - applied at boot, before the game's loader fills its settings block, and lost
 * at every level load. Now held at each frame start (dpl_menu_frame_start) while BLOB ONLY / OFF. */
/* r274 (the coordinator's write watch): the per-frame writer is slot 3's [0x339BC4]->0xB7A10 (0x1C9D88), which
 * re-applies the game's graphics options every frame through [0x339918]->vtbl+0x6C(id, &value); id 3, from the
 * option's own storage [[0x339BC4] + 0x24F8], writes [0x3E0048]. So the source is held (the game's re-apply then
 * keeps the shadows off, whatever the frame order), and the flag itself too, for this frame. */
static unsigned g_shadow_rehold;
static uint32_t g_shadow_src_saved, g_shadow_src_mgr;
static int g_shadow_src_held;
/* gxm97 RAIN: the render's dpl_rain_live turned: the sun, the clouds and the shadows follow; the rows keep their values */
static void rain_follow(void)
{
    static int was, pic;
    if (__builtin_expect(dpl_pic_live != pic, 0)) { pic = dpl_pic_live; glow_one(); }
    const int now = dpl_rain_live | (dpl_movie_live ? 4 << MOVIE_DAY : 0);   /* port (12-26): the game's clouds follow MOVIE LIGHT's evening too */
    if (now == was) return;
    was = now;
    if (have_sky()) sky_apply();
    ap_shadows(g_shadow_row, 0);
    MLOG("weather: %s%s%s (sun, clouds, shadows)\n", (was & 3) == 2 ? "snow" : was & 3 ? "rain" : was ? "" : "off", was > 4 && was & 3 ? " + " : "", was & 8 ? "movie light" : was & 4 ? "movie light, by night" : "");
}
static void shadows_frame(void)
{
    const uint32_t mgr = X_M32(0x339BC4u);
    const int mgr_ok = mgr >= 0x80000000u && mgr < 0x84000000u;
    if (g_shadow_held) {
        if (mgr_ok) {
            if (!g_shadow_src_held || g_shadow_src_mgr != mgr) {   /* a new manager (a level load): its own value saved */
                g_shadow_src_saved = X_M32(mgr + 0x24F8u); g_shadow_src_mgr = mgr; g_shadow_src_held = 1;
            }
            if (X_M32(mgr + 0x24F8u) != 1u) X_W32(mgr + 0x24F8u) = 1u;
        }
        if (X_M32(0x3E0048u) != 1u) {
            X_W32(0x3E0048u) = 1u;
            if (g_shadow_rehold++ < 4) MLOG("shadows: the game set its shadow flag back; held off again (%u times)\n", g_shadow_rehold);
        }
    } else if (g_shadow_src_held) {                         /* FULL again: the option's storage as the game had it */
        if (mgr_ok && g_shadow_src_mgr == mgr) X_W32(mgr + 0x24F8u) = g_shadow_src_saved;
        g_shadow_src_held = 0;
    }
}
/* draw distance: the decomp cull row's distance test (dpl_cull_max_dist, 0 = the game's cull exactly): an instance
 * whose bounding sphere lies wholly beyond D from the cull view's camera is not drawn (DplCull, both batch loops and
 * the parallel worker). On the busy street the median instance is 70-80 units away and 90% are within ~270, so
 * 400 drops little but the skyline and the saving starts below 300 (13-25% of records at 200), where the haze still
 * shows 28% of a model (pop-in). The far plane [0x2F7AFC] = 8000 is left alone: the CPU cull's frustum (0x1E0F20)
 * has no far plane, so it would only save GPU work, and the sky model may sit beyond it. Fog left alone too. */
extern float dpl_cull_max_dist __attribute__((weak));
static const float k_far[] = { 0.0f, 400.0f, 300.0f, 200.0f };
static const char *const k_far_l[] = { "FULL", "400", "300", "200" };
static void ap_far(int v, int changed) { (void)changed; dpl_cull_max_dist = k_far[v & 3]; }
static int have_cullmax(void) { return &dpl_cull_max_dist != NULL; }
/* particles: the decomp row for 0x131290, the only place particle draws are submitted (dpl_particles_off: it returns
 * at once; the particles keep living and reappear as they are) */
extern uint32_t dpl_particles_off __attribute__((weak));
static int have_particles(void) { return &dpl_particles_off != NULL; }
static void ap_particles(int v, int changed) { (void)changed; dpl_particles_off = !v; }
/* the game's own particle fade by distance (set once at start-up by 0x28A520, nothing writes them later): far
 * [0x30EB6C] = 75 (also the radius world ambient emitters are spawned in), fade width [0x30EB68] = 20 (> 0: divided
 * by), near [0x330FC4] = far - fade. Effects whose definition lacks flag 2 ignore distance. */
static const float k_pfar[3][3] = { { 75.0f, 20.0f, 55.0f }, { 55.0f, 15.0f, 40.0f }, { 40.0f, 10.0f, 30.0f } };
static const char *const k_pfar_l[] = { "FULL (75)", "55", "40" };
static void ap_pfar(int v, int changed)
{
    (void)changed;
    const float *f = k_pfar[v % 3];
    uint32_t u;
    memcpy(&u, &f[0], 4); X_W32(0x30EB6Cu) = u;
    memcpy(&u, &f[1], 4); X_W32(0x30EB68u) = u;
    memcpy(&u, &f[2], 4); X_W32(0x330FC4u) = u;
}
static int have_reflect(void) { return &dpl_reflections_off != NULL; }
static void ap_reflect(int v, int changed) { (void)changed; dpl_reflections_off = !v; }
static int g_osd = 1;
static void ap_osd(int v, int changed) { (void)changed; g_osd = v; }
static void ap_setup_rt(int v, int changed) { (void)changed; if (dpl_render_get(DPL_RS_SETUP_RT) != v) dpl_render_set(DPL_RS_SETUP_RT, v); }
static void ap_vsc(int v, int changed) { (void)changed; if (dpl_render_get(DPL_RS_VSC_DELTA) != v) dpl_render_set(DPL_RS_VSC_DELTA, v); }
extern int xd3d_vsc_dedup __attribute__((weak));   /* xd3d_dpl.inc: constant uploads that change nothing are dropped */
static int have_dedup(void) { return &xd3d_vsc_dedup != NULL; }
static void ap_dedup(int v, int changed) { (void)changed; xd3d_vsc_dedup = v; }
static void ap_defer(int v, int changed) { (void)changed; if (dpl_render_get(DPL_RS_DEFER_INPUTS) != v) dpl_render_set(DPL_RS_DEFER_INPUTS, v); }
static void ap_defertex(int v, int changed) { (void)changed; if (dpl_render_get(DPL_RS_DEFER_TEX) != v) dpl_render_set(DPL_RS_DEFER_TEX, v); }
static void ap_zclip(int v, int changed) { (void)changed; if (dpl_render_get(DPL_RS_ZCLIP) != v) dpl_render_set(DPL_RS_ZCLIP, v); }
static const char *const k_gxd_l[] = { "VITAGL", "GXM DIRECT" };
static const char *const k_gxd_own_l[] = { "GL LAYER", "GXM DIRECT" };   /* r280: own-layer builds have no vitaGL */
static void ap_gxd(int v, int changed) { (void)changed; if (dpl_render_get(DPL_RS_GXD) != v) dpl_render_set(DPL_RS_GXD, v); }
/* PO-7 (port, 11-30): VERTEX CONSTANTS PACKED - GPU's gxm58 B2 REV 3 (research/gpu_b2r3_1127: README_B2_rev2.txt section 2,
 * README_B2_REV3.txt): dpl_render_vgl.c's int dpl_vs_remap, exported, initializer 0 = this row's default (no k_boot_apply or
 * k_dflt_moves entry). ON: a trimmed vertex program reads dense constant slots and each draw uploads only the rows it reads
 * (core 1's uniform upload). LIVE: read at every program lookup (program_for, key dbg bit 29), so a change builds the other
 * program set at its next draws, never mixed; the first ON of a boot takes the 98,816 B map block from the newlib heap.
 * EXACT EXPECTED, not yet proven on the device (D1): default OFF. SAVED. A/B ROW entry (README D2). The boot pass (COMPILE
 * SHADERS, prog_texts_cb) runs before this menu reads options.txt, so it sees the initializer: research/b2row_1130/README.txt */
extern int dpl_vs_remap __attribute__((weak));
static int have_vsremap(void) { return &dpl_vs_remap != NULL; }
static void ap_vsremap(int v, int changed) { (void)changed; dpl_vs_remap = v != 0; }
/* PIXEL SHADERS FAST (GPU backend 12-21, gxm92, research/gpu_psfast_1221; NOTES_R474 4 A, ADD96 BA328 / BA333): dpl_render_vgl.c's
 * int dpl_ps_fastprec, exported, initializer 0 = this row's default. ON: the game's pixel programs compiled with fastprecision
 * (key dbg bit 30: a change builds or finds the other set at its next draws, never mixed; both sets stay, OFF is instant). NOT
 * EXACT (the picture may change): default OFF. SAVED. A/B ROW entry. vita/dpl_settings.c reads the saved key before the boot
 * pass, so SPECIAL CONFIGURATIONS -> Compile shaders compiles the fast set when this row is saved ON. */
/* ROAD REFLECTIONS (GPU backend 12-22, gxm93, research/gpu_wetroad_1222; the user's ask, ADD96 BA351 / BA354): dpl_render_vgl.c's int dpl_road_refl, exported,
 * initializer 0 = this row's default. LIVE: read at every draw, its own programs (key bit 11). NOT EXACT: default OFF. FULL (a ray march) is a later value 2 */
extern int dpl_road_refl;
static const char *const k_roadrefl_l[] = { "OFF", "WET ROAD", "ROAD + SIDEWALKS" };
static void ap_roadrefl(int v, int changed) { (void)changed; dpl_road_refl = v < 0 ? 0 : v > 2 ? 2 : v; }
/* RAIN (GPU backend 12-23, gxm97, research/gpu_wetrain_1223r2; the user's ask): dpl_render_vgl.c's int dpl_rain, exported, initializer 0 = this row's default. ON, in the
 * race state only (dpl_rain_live, set by the render at each present): streaks, an overcast sky, wet ground by day too; and from here (rain_follow, rain_env) grey light,
 * grey and nearer fog, no sun, moon or game clouds, SHADOWS held at BLOB ONLY. The rows themselves are not changed. NOT EXACT.
 * WET ROAD SHADER (a test row): dpl_wet_old, 1 = R479's wet program, for the A/B of the new one; acts with ROAD REFLECTIONS = WET ROAD and no rain. 2 (gxm99) = the new one with
 * tex2Dproj in place of its own division, on all wet ground, rain too */
extern int dpl_rain, dpl_wet_old;
/* gxm100 (GPU-56, research/gpu_weather_1223r2; the user's ask, ADD96 BA398): the row is WEATHER now, the key stays "rain": 0 OFF, 1 RAIN, 2 SNOW.
 * WHEEL SPRAY + TRACKS: dpl_wheel_fx, exported, initializer 1 = this row's default; read at each present; acts only with rain or snow (row_idle) */
extern int dpl_wheel_fx, dpl_snow_lvl, dpl_splash_rain, dpl_splash_snow, dpl_car_mirror;   /* the last three hold the rows' values; LIVE, but SNOW ON THE GROUND compiles once between 1 LIGHT and the others (gxm101) */
static const char *const k_snowlvl_l[] = { "1 LIGHT", "2 WHITER", "3 WHITE", "4 DEEP SNOW" }, *const k_splash_l[] = { "A FEW", "B MANY", "C BIG SPLASH" };
static void ap_snowlvl(int v, int changed) { (void)changed; dpl_snow_lvl = v < 0 || v > 3 ? 0 : v; }
/* SNOW BY DAY (GPU backend 12-24, gxm109; 12-25 gxm110, GPU-69, research/gpu_snowlight_1225, the user's ask): dpl/gxm/rain.inc's int dpl_snow_day, exported, initializer 1 = the row's default AS AT NIGHT.
 * LIVE: read at every ground draw with snow, a value for the shader (no compile, no dry ground); the later the hour, the less it does: at night nothing. NOT EXACT, as all of WEATHER; acts only with snow (row_idle) */
extern int dpl_snow_day;
static const char *const k_snowday_l[] = { "DARKER", "AS AT NIGHT", "BRIGHTER", "BRIGHTEST" };
static void ap_snowday(int v, int changed) { (void)changed; dpl_snow_day = v < 0 || v > 3 ? 1 : v; }
static void ap_splashr(int v, int changed) { (void)changed; dpl_splash_rain = v < 0 || v > 2 ? 0 : v; }
static void ap_splashs(int v, int changed) { (void)changed; dpl_splash_snow = v < 0 || v > 2 ? 1 : v; }
static const char *const k_rain_l[] = { "OFF", "RAIN", "SNOW" };
static void ap_rain(int v, int changed) { (void)changed; dpl_rain = v < 0 || v > 2 ? 0 : v; }
/* port (12-26, research/port_look_1226, the user's ask) */
static const char *const k_satur_l[] = { "BLACK AND WHITE", "LOW", "GAME", "HIGH", "VERY HIGH" };
static const char *const k_nightl_l[] = { "DARKEST", "DARKER", "GAME", "BRIGHTER", "BRIGHTEST" };
static void ap_movielight(int v, int changed) { (void)changed; dpl_movie_light = v != 0; }
static void ap_saturation(int v, int changed) { (void)changed; dpl_saturation = v < 0 || v > 4 ? 2 : v; }
static void ap_nightlight(int v, int changed) { (void)changed; dpl_night_light = v < 0 || v > 4 ? 2 : v; }
static void ap_wheelfx(int v, int changed) { (void)changed; dpl_wheel_fx = v != 0; }
extern int dpl_vita_icons;                              /* port (12-24): VITA BUTTON ICONS (dpl_vitaicons.c) */
static void ap_vitabtn(int v, int changed) { (void)changed; dpl_vita_icons = v != 0; }   /* read at each text layout and texture request */
extern int dpl_hdmodels, dpl_car_env; extern int dpl_hd_state(void);   /* port (12-26, research/port_hdswap_1226): the render: HD MODELS, CAR REFLECTIONS */
static const char *const k_hdmodels_l[] = { "OFF", "TK + HIS CAR", "TK ONLY", "CAR ONLY" };
static const char *const k_carenv_l[] = { "GAME", "REAL", "STRONG" };
extern int dpl_hdpaint;   /* port (12-27, research/port_alphakill_1227): the render: HD CAR PAINTWORK, 0 = the finer pictures, 1 = the first ones */
static const char *const k_hdpaint_l[] = { "NEW", "FIRST" };
static void ap_hdpaint(int v, int changed) { (void)changed; dpl_hdpaint = v == 1; }
static void ap_hdmodels(int v, int changed) { (void)changed; dpl_hdmodels = v < 0 || v > 3 ? 0 : v; }
static void ap_carenv(int v, int changed) { (void)changed; dpl_car_env = v < 0 || v > 2 ? 0 : v; }
static void ap_carmirror(int v, int changed) { (void)changed; dpl_car_mirror = v != 0; }   /* gxm102 (GPU-58): read at each present and by the render thread; acts only in the rain (row_idle) */
static const char *const k_wetold_l[] = { "NEW", "AS R479", "NEW, PROJECTED" };
static void ap_wetold(int v, int changed) { (void)changed; dpl_wet_old = v < 0 || v > 2 ? 0 : v; }
/* ROAD REFLECTION STRENGTH (GPU backend 12-22, gxm94, research/gpu_wetstrength_1222; the user's ask, ADD96 BA368): dpl_render_vgl.c's int dpl_road_str, exported,
 * initializer 0 = this row's default LIGHT. LIVE: read at every wet draw, a value for the shader (no compile). Does nothing with ROAD REFLECTIONS OFF: grey (row_idle) */
extern int dpl_road_str;
static const char *const k_roadstr_l[] = { "LIGHT", "STRONG" };
static const char *const k_roadshine_l[] = { "GAME", "STRONG", "EXTRA" };
static void ap_roadshine(int v, int changed) { (void)changed; dpl_road_shine = v < 0 || v > 2 ? 0 : v; }   /* gxm107 (GPU-66): shine_apply, every frame boundary */
static void ap_roadstr(int v, int changed) { (void)changed; dpl_road_str = v == 1; }
/* FOG KEYED SHADERS (GPU backend 12-23, gxm96, research/gpu_fogkey_1223, ADD96 BA379): dpl_render_vgl.c's int dpl_fog_key, exported, initializer 1 = this row's default.
 * LIVE: read at every draw, a program key; both sets stay, so a change back is instant. EXACT. SAVED. A/B ROW entry */
extern int dpl_fog_key;
static void ap_fogkey(int v, int changed) { (void)changed; dpl_fog_key = v != 0; }
extern int dpl_ps_fastprec;
static void ap_psfast(int v, int changed) { (void)changed; dpl_ps_fastprec = v != 0; }
/* DRAW RECORDS NATIVE (M6 12-21, ADD96 BA332): dpl_m6_viewrec_hle.c's int dpl_viewrec_nat, exported, initializer 0 = this
 * row's default. ON: the draw records 0x25EAD0 (the instances' records under the view's submit set, and their near
 * records) are built by one native piece instead of the 31 generated bodies; EXACT. Read at each call. A/B ROW entry. */
extern int dpl_viewrec_nat __attribute__((weak));
static int have_viewrec(void) { return &dpl_viewrec_nat != NULL; }
static void ap_viewrec(int v, int changed) { (void)changed; dpl_viewrec_nat = v != 0; }
/* HUD EVENTS NATIVE (M6 12-22, ADD96 BA336 5): dpl_m6_hudev_hle.c's int dpl_hudev_nat, exported, initializer 0 = this row's default.
 * ON: the HUD pass (0x1C9DD0) runs dpl_m6_hudev_hle.c and the caller copies of dpl_m6_hudevc_hle.c, OFF: the lifts; EXACT. Read at each call. A/B ROW entry. */
extern int dpl_hudev_nat __attribute__((weak));
static int have_hudev(void) { return &dpl_hudev_nat != NULL; }
static void ap_hudev(int v, int changed) { (void)changed; dpl_hudev_nat = v != 0; }
/* OCCLUSION SHAPES NATIVE (M6 12-22, ADD96 BA371): dpl_m6_occ_hle.c's int dpl_occ_nat, exported, initializer 1 = this row's default (R479).
 * ON: 0x1E1970 (one occluder offered to the view's list) runs hand code, OFF: the typed body; EXACT. Read at each call. A/B ROW entry. */
extern int dpl_occ_nat __attribute__((weak));
static int have_occnat(void) { return &dpl_occ_nat != NULL; }
static void ap_occnat(int v, int changed) { (void)changed; dpl_occ_nat = v != 0; }
/* DRAW SERIES (port, 12-11): the GPU backend's gxm69 (dpl/gxm/series.inc's int dpl_draw_series, exported, initializer 3 = this row's default): a draw whose
 * program, textures and state equal the draw before it joins that draw's record and goes out as a small draw of its own. The apply only stores the value;
 * the next draw takes it (a held record is committed first). It does nothing while DRAW MERGE is on (row_idle: grey). Saved since 12-14, default ON.
 * ON only after VERIFY showed members checked and 0 differences in the same build (RULINGS_1211_ADD25 C4, ADD35 N3). */
extern int dpl_draw_series __attribute__((weak));
static const char *const k_drseries_l[] = { "OFF", "COUNT", "VERIFY", "ON" };
static int have_drseries(void) { return &dpl_draw_series != NULL; }
static void ap_drseries(int v, int changed) { (void)changed; dpl_draw_series = v < 0 ? 0 : v > 3 ? 3 : v; }
static const char *const k_pic_l[] = { "NATIVE 960X544", "640X480 CROPPED", "4:3 WITH BARS" };
static void ap_picture(int v, int changed) { (void)changed; if (dpl_render_get(DPL_RS_PICTURE) != v) dpl_render_set(DPL_RS_PICTURE, v); }
static const char *const k_rs_game_l[] = { "100%", "90%", "75%", "67%", "50%", "DYNAMIC" };
static const char *const k_rs_menu_l[] = { "100%", "90%", "75%", "67%" };
static void ap_rs_game(int v, int changed) { (void)changed; if (dpl_render_get(DPL_RS_SCALE_GAME) != v) dpl_render_set(DPL_RS_SCALE_GAME, v); }
/* gxm86 MENU FRAME RATE (GPU backend, 12-16; GPU-30, the user's request: heat and battery in menus): dpl/gxm/xgl_core.c's int dpl_menu_fps
 * (initializer 60 = this row's default). At 30 every menu frame (the front end, the pause menu, this menu; the renderer's class != 0) is
 * shown for 2 vblanks; game frames as before. The 5 s line "MENU FRAME RATE". A plain extern: xgl_core.c is in every eboot. */
extern int dpl_menu_fps;
static void ap_menufps(int v, int changed) { (void)changed; dpl_menu_fps = v <= 30 ? 30 : 60; }
static void ap_rs_menu(int v, int changed) { (void)changed; if (dpl_render_get(DPL_RS_SCALE_MENU) != v) dpl_render_set(DPL_RS_SCALE_MENU, v); }
static void ap_vsfix(int v, int changed) { (void)changed; if (dpl_render_get(DPL_RS_VSFIX) != v) dpl_render_set(DPL_RS_VSFIX, v); }
static void ap_par(int v, int changed) { (void)changed; dpl_par_enabled = v; }
static void ap_timers(int v, int changed)
{
    extern void dpl_pad_boot_set(int play, int on) __attribute__((weak));   /* R446: vita/xk_os_vita_dpl.c, 2 = DECOMP TIMERS' request */
    extern int dpl_boot_timers __attribute__((weak));   /* R446: only that port's setter knows 2 (an older one reads any non-0 as PAD REPLAY's) */
    uint32_t on = (uint32_t)(v == 1);            /* R446: 2 = AT NEXT BOOT: off now, on from the next boot's frame 0 */
    if (changed && dpl_pad_boot_set && &dpl_boot_timers) dpl_pad_boot_set(2, v == 2);
    else if (changed && v == 2) MLOG("[fail] DECOMP TIMERS AT NEXT BOOT: this build's port has no boot timers: nothing written\n");
    if (&dpl_tick_split) dpl_tick_split = on;
    if (&dpl_render_split) dpl_render_split = on;
    if (&dpl_veh_split) dpl_veh_split = on;
    if (&dpl_rec_split) dpl_rec_split = on;
    if (&dpl_mat_split) dpl_mat_split = on;
    if (&dpl_draw_timing) dpl_draw_timing = on;
    { extern uint32_t dpl_sweep_split __attribute__((weak)); if (&dpl_sweep_split) dpl_sweep_split = on; }   /* P2 (11-15) WHEEL RAYS TYPED */
    { extern uint32_t dpl_offload_split __attribute__((weak)); if (&dpl_offload_split) dpl_offload_split = on; }
    { extern uint32_t dpl_d6_count __attribute__((weak)); if (&dpl_d6_count) dpl_d6_count = on; }   /* P2 (11-15) [d6] COUNTER */
    if (&dpl_slot3_split) dpl_slot3_split = on;   /* M6 (11-16) VIEW TRAVERSAL SPLIT: before, 1 from boot and never printed */
    if (&dpl_fxlist_split) dpl_fxlist_split = on;
    if (&dpl_sky_split) dpl_sky_split = on;
    if (&dpl_cam_split) dpl_cam_split = on;   /* M6 (11-29) TIMED-COPY CENSUS: before, 1 from boot, set by nothing, never printed */
    if (&dpl_heap_split) dpl_heap_split = on;
    if (&dpl_imgfind_timing) dpl_imgfind_timing = on;
    if (&dpl_enterlog_sites) dpl_enterlog_sites = on | (uint32_t)(&dpl_enter_log && dpl_enter_log);   /* ENTER LOG reads its call counts */
}
/* R446: vita/xk_os_vita_dpl.c dpl_pad_boot, before the guest's first instruction, for pad_boot.txt's "timers" line */
int dpl_menu_timers_now(int on) { if (!have_timers()) return 0; ap_timers(on ? 1 : 0, 0); return 1; }
static void ap_cap(int v, int changed) { (void)changed; dpl_tick_cap_s = k_cap_s[v & 3]; }
extern void dpl_cores_set_layout(int layout) __attribute__((weak));   /* dpl_cores.c: where the port's threads run */
extern int dpl_cores_role_core(int role) __attribute__((weak));
/* An option's help with the cores filled in as they are now (the layout, and CPU 3 given or refused):
 * {R} the render thread's, {W} the parallel worker's, {M} the music decoder's (the helpers go with it), {D} the draw
 * passes' own thread's (it is made when OWN CORE is first chosen: '?' before) */
static int restart_rows(char *names, unsigned cap);   /* ideas_1129 RESTART NOW (below the table): help_live's {N} */
static const char *help_live(const char *help, char *out, size_t cap)
{
    if (!help || !strchr(help, '{')) return help;
    size_t k = 0;
    for (const char *p = help; *p && k + 2 < cap; ++p) {
        if (p[0] == '{' && p[1] == 'N' && p[2] == '}') {   /* ideas_1129 RESTART NOW: the rows a restart now would change */
            char nm[96];
            restart_rows(nm, sizeof nm);
            for (const char *q = nm; *q && k + 2 < cap; ++q) out[k++] = *q;
            p += 2;
            continue;
        }
        int role = -1;
        if (p[0] == '{' && p[1] && p[2] == '}') role = p[1] == 'R' ? 1 : p[1] == 'W' ? 4 : p[1] == 'M' ? 3 : p[1] == 'D' ? 6 : -1;
        if (role < 0) { out[k++] = *p; continue; }
        int core = dpl_cores_role_core ? dpl_cores_role_core(role) : -1;
        out[k++] = core >= 0 && core <= 3 ? (char)('0' + core) : '?';
        p += 2;
    }
    out[k] = 0;
    return out;
}
static const char *const k_layout_l[] = { "CLASSIC", "HALO-STYLE" };
static int have_cores(void) { return dpl_cores_set_layout != NULL; }
static void ap_layout(int v, int changed) { (void)changed; dpl_cores_set_layout(v); }
extern int dpl_cores_cpu3(void) __attribute__((weak));
static const char *const k_cpu3_l[] = { "NOT CHECKED YET", "NOT AVAILABLE", "AVAILABLE" };
static int cpu3_state(void) { int v = dpl_cores_cpu3 ? dpl_cores_cpu3() : -1; return v > 0 ? 2 : v == 0 ? 1 : 0; }
extern int dpl_offload_available(void) __attribute__((weak));     /* dpl_offload.c: the draw passes on core 2 */
extern void dpl_offload_set_mode(int mode) __attribute__((weak));
static const char *const k_offload_l[] = { "OFF (GAME THREAD)", "SYNC TEST", "ON (RENDER CORE)", "ON (OWN CORE)" };
static int have_offload(void) { return dpl_offload_available && dpl_offload_set_mode && dpl_offload_available(); }
/* r290: a sync row (the offload can only start once the game is up), but applied only until the mode first sticks and
 * afterwards on a change - before, it put its mode back every frame and an rtrig rgmode= switch could not hold */
static void ap_offload(int v, int changed)
{
    extern int dpl_offload_mode(void) __attribute__((weak));
    static int applied = -1;
    if (!changed && applied == v) return;
    dpl_offload_set_mode(v);
    if (!dpl_offload_mode || dpl_offload_mode() == v) applied = v;   /* it stuck: from now on only a change applies */
}
/* r268: the OWN CORE flicker fix (xd3d.c xd3d_rg_guard, default 1): a D3D state call the game thread makes while the
 * region thread draws (the ticks' immediate mesh draws) waits for the region first */
/* r275 (the GPU-backend session's hand-off gxm1): the render thread's vertex cache by stream (gxm/vcache2.inc,
 * int dpl_vc_stream = 1; 0 the old per-input cache) and its profiler lines (gxm/gxm_prof.inc, int dpl_gxm_prof = 1) */
extern int dpl_vc_stream __attribute__((weak));
extern int dpl_gxm_prof __attribute__((weak));
static int have_vcstream(void) { return &dpl_vc_stream != NULL; }
static void ap_vcstream(int v, int changed) { (void)changed; dpl_vc_stream = v != 0; }
/* gxm88 K0 DRAW MEMO (GPU backend, 12-16; ADD96 BA160): dpl/gxm/k0memo.inc's int dpl_k0memo (initializer 1 = this row's default; ON since R470, ADD96 BA187). ON: draws
 * out of the 1978 city's model block (k0) reuse their index range and vertex cache entries frame to frame (no index scan, probe or check);
 * trusted by k0's table words, re-checked once a frame, a slot drawn the normal way once in 64 frames. The 5 s line "K0 DRAW MEMO".
 * A plain extern: dpl_render_vgl.c is in every eboot. */
extern int dpl_k0memo;
static void ap_k0memo(int v, int changed) { (void)changed; dpl_k0memo = v != 0; }
/* r282 (gxm4, gxm/recside.inc): a draw's combiner constants not copied again when they equal the last draw's */
extern int dpl_psc_dedup __attribute__((weak));
static int have_pscdedup(void) { return &dpl_psc_dedup != NULL; }
static void ap_pscdedup(int v, int changed) { (void)changed; dpl_psc_dedup = v != 0; }
/* r285 (the M3 experiment, XV_COW_CHECK builds): the A9's page copy / compare / merge times measured once (dpl_cow_bench.c) */
extern int dpl_cow_bench_run __attribute__((weak));
static int have_cowbench(void) { return &dpl_cow_bench_run != NULL; }
static void opt_reset(const char *key);
static void ap_cowbench(int v, int changed) { if (changed && v) { dpl_cow_bench_run = 1; opt_reset("cowbench"); } }
/* r338 (dpl_jobs.c): the jobs' runtime - spin budgets at the joins and in the workers, the job threads' priorities, the NEON
 * page copy / compare, a one-time bench */
extern int dpl_job_spin_join __attribute__((weak)), dpl_job_spin_go __attribute__((weak)), dpl_fast_pages __attribute__((weak)),
           dpl_job_bench_run __attribute__((weak));
extern int dpl_job_prio[3] __attribute__((weak));
static const char *const k_jobspin_l[] = { "OFF", "50 US", "200 US", "1 MS" };
static const int k_jobspin_v[] = { 0, 50, 200, 1000 };
static const char *const k_gospin_l[] = { "OFF", "20 US", "100 US", "500 US" };
static const int k_gospin_v[] = { 0, 20, 100, 500 };
static const char *const k_jobprio_l[] = { "-30 (HIGHEST)", "-20", "-15 (R337 JOBS)", "-5", "0 (RENDER'S)", "+10" };
/* r413 (port, region check 11-09): MIXER CORE - the audio mixer dpl_mix0's core (vita/xk_os_vita_dpl.c dpl_mix_poll moves it, with
 * a read-back, and writes the 5 s [audio] mixer line); 2 = where it is made, the draw core, which it preempts at priority 64 */
extern int dpl_mix_core __attribute__((weak));
extern void dpl_mix_poll(void) __attribute__((weak));
static const char *const k_mixcore_l[] = { "2 (THE DRAW CORE)", "1 (RENDER'S, DEFAULT)", "3" };
static const int k_mixcore_core[] = { 2, 1, 3 };
static int have_mixcore(void) { return &dpl_mix_core != NULL && dpl_mix_poll; }
static void ap_mixcore(int v, int changed) { (void)changed; dpl_mix_core = k_mixcore_core[v]; }
/* gxm56 rev 2 (board PO-5c, ideas_1129 dq-pin-off-core0): DISPLAY QUEUE CORE - SceGxm's display queue thread, which flips
 * the frame. GXM makes it on core 0 beside the game (R458 EV1: 0.84-0.89 ms a frame there, never moved). dpl/gxm/xgl_core.c
 * xgl_dq_pin (GPU's): 0 OFF = GXM's own cores (the default = its initializer), 1 core 3, 2 core 2; the thread applies it
 * itself at its next flip and the swap logs it ("DISPLAY QUEUE PIN (gxm56)"). The same picture. THREAD DETAIL's item. */
extern int xgl_dq_pin __attribute__((weak));
static const char *const k_dqpin_l[] = { "OFF (GXM'S: CORE 0)", "3", "2" };
static int have_dqpin(void) { return &xgl_dq_pin != NULL; }
static void ap_dqpin(int v, int changed) { (void)changed; xgl_dq_pin = v >= 0 && v <= 2 ? v : 0; }
/* A9 (port, 11-17): AUDIO LOCK LW - the audio lock (vita/xk_os_vita_dpl.c dpl_audio_lw: its initializer 0 = the default; read by
 * xita/recomp/kernel/xk_audio.c and dpl/dpl_wma.c too). ON: the mixer lets a waiting game thread in between two voices of a
 * grain (from the next grain), the lock is an LwMutex (from the next frame start), and the WMA pull's 5 s line is printed out
 * of the lock; the 5 s "[audio] lock hand-overs" line while ON. At once; not saved (opt_unsaved): every boot starts OFF
 * (A9 v2, 11-17, review L1: an ON that hangs before the menu can be reached must not come back at every boot). */
extern uint32_t dpl_audio_lw __attribute__((weak));
static int have_audiolw(void) { return &dpl_audio_lw != NULL && dpl_mix_poll; }
static void ap_audiolw(int v, int changed) { (void)changed; dpl_audio_lw = v != 0; }
/* A9b (port, 11-17): FAST AUDIO MIX - xita/recomp/kernel/xk_audio.c dpl_audio_fastmix (int, initializer 1 = the row's default),
 * read once a grain under the mixer lock: ON mixes each voice in registers (one loop per form: mono, stereo, silent, any), PCM16
 * copied, ADPCM by table, NEON clip. EXACT: the same output samples and voice state (host test research/r449_prep_1117/a9b/test).
 * Takes effect at the next grain. Not saved (opt_unsaved): every boot starts ON. R457 (11-24, the coordinator's B4 answer):
 * default 0 -> 1 (the host proof + sitting 3's B4 legs); the initializer is 1 only under XV_GAME_DPL with __vita__, else 0.
 * R449-R456: default 0, unsaved for its A/B like AUDIO LOCK LW (review L2). With AUDIO LOCK LW on it yields between voices
 * too (review M1 merge). */
extern int dpl_audio_fastmix __attribute__((weak));
static int have_fastmix(void) { return &dpl_audio_fastmix != NULL; }
static void ap_fastmix(int v, int changed) { (void)changed; dpl_audio_fastmix = v != 0; }
/* r413 (port, region check 11-09): D3D DRAW NO CLOCK - the draw HLEs' two clock reads (xita/recomp/kernel/xd3d.c) */
extern int xd3d_draw_noclock __attribute__((weak));
static int have_drawnoclk(void) { return &xd3d_draw_noclock != NULL; }
static void ap_drawnoclk(int v, int changed) { (void)changed; xd3d_draw_noclock = v != 0; }
static const int k_jobprio_v[] = { -30, -20, -15, -5, 0, 10 };
static int have_jobs(void) { return &dpl_job_spin_join != NULL; }
static void ap_jobspin(int v, int changed) { (void)changed; dpl_job_spin_join = k_jobspin_v[v < 0 ? 0 : v > 3 ? 3 : v]; }
static void ap_gospin(int v, int changed) { (void)changed; dpl_job_spin_go = k_gospin_v[v < 0 ? 0 : v > 3 ? 3 : v]; }
static void ap_prio(int g, int v) { if (&dpl_job_prio) dpl_job_prio[g] = k_jobprio_v[v < 0 ? 0 : v > 5 ? 5 : v]; }
static void ap_wprio(int v, int changed) { (void)changed; ap_prio(0, v); }
static void ap_aiprio(int v, int changed) { (void)changed; ap_prio(1, v); }
static void ap_rgprio(int v, int changed) { (void)changed; ap_prio(2, v); }
static void ap_fastpages(int v, int changed) { (void)changed; dpl_fast_pages = v != 0; }
/* r384: one deliberate data abort, to test the crash path (dpl_crash.c): the record, then the system's dialog, no forced power-off */
int dpl_crash_test = 0;
static void ap_crashtest(int v, int changed)
{
    dpl_crash_test = v;
    extern void dpl_log_flush(void);
    if (changed && v) { opt_reset("crashtest"); MLOG("crash test: a store to address 8 now\n"); dpl_log_flush(); *(volatile uint32_t *)8 = 1; }
}
/* FREEZE TEST (port, 12-24; dpl_freeze.inc): one thread stands still for 25 s on purpose, to see the log's FREEZE REPORT name it */
extern volatile int dpl_freeze_test __attribute__((weak));
static const char *const k_frztest_l[] = { "OFF", "RENDER THREAD", "DRAW THREAD" };
static int have_frztest(void) { return &dpl_freeze_test != NULL; }
static void ap_frztest(int v, int changed) { if (changed && v) { dpl_freeze_test = v; opt_reset("freezetest"); } }
static void ap_jobbench(int v, int changed) { if (changed && v) { dpl_job_bench_run = 1; opt_reset("jobbench"); } }
/* r287 (material's R2): the draw passes skip a SetTexture / SetPixelShaderConstant that would change nothing (xd3d queries) */
extern int dpl_tex_skip __attribute__((weak)), dpl_psc_skip __attribute__((weak));
static int have_texskip(void) { return &dpl_tex_skip != NULL; }
static void ap_texskip(int v, int changed) { (void)changed; dpl_tex_skip = v != 0; }
static int have_pscskip(void) { return &dpl_psc_skip != NULL; }
static void ap_pscskip(int v, int changed) { (void)changed; dpl_psc_skip = v != 0; }
/* r289 (recchain 19): the draw-list sort as native C (dpl_lod_sortn_hle.c; OFF: the typed sort DplDrawSort) */
extern int dpl_sort_native __attribute__((weak));
static int have_sortnative(void) { return &dpl_sort_native != NULL; }
static void ap_sortnative(int v, int changed) { (void)changed; dpl_sort_native = v != 0; }
extern int dpl_sort_native_2a __attribute__((weak));   /* recchain (12-19, RC-20): the native sort takes lists with kind 0x2A in a depth pass (dpl_lod_sortn_hle.c) */
static int have_sort2a(void) { return &dpl_sort_native_2a != NULL; }
static void ap_sort2a(int v, int changed) { (void)changed; dpl_sort_native_2a = v != 0; }
/* r289 (physics P2): the vehicle part walk 0x18A710 as native C (dpl_vehnat_hle.c; OFF: the typed walk) */
extern int dpl_veh_native __attribute__((weak));
static int have_vehnative(void) { return &dpl_veh_native != NULL; }
extern int dpl_veh_job __attribute__((weak));   /* r312 (physics F1): VEHICLES OWN CORE wins over VEH PAR / VEH NATIVE */
static int vehjob_on(void) { return &dpl_veh_job && dpl_veh_job; }
static void ap_vehnative(int v, int changed) { (void)changed; dpl_veh_native = v != 0 && !vehjob_on(); }
/* r294 (gxm7): the record-side cuts (gxm/recside.inc) and how often the draw core wakes the render thread
 * (dpl_render_vgl.c). Applied when the row changes (and once at boot), so rtrig recfast= / rqwake= hold. */
extern int dpl_rec_fast __attribute__((weak)), dpl_rq_wake_every __attribute__((weak));
static int have_recfast(void) { return &dpl_rec_fast != NULL; }
static void ap_recfast(int v, int changed)
{
    static int applied = -1;
    if (!changed && applied == v) return;
    dpl_rec_fast = v != 0;
    applied = v;
}
/* r306 (gxm10, M2 step B1): the vertex inputs made on the render thread (0 off, 1 on, 2 verify: a test mode).
 * Applied when the row changes (and once at boot), so rtrig reclate= holds. */
extern int dpl_rec_late __attribute__((weak));
static const char *const k_reclate_l[] = { "OFF", "ON", "VERIFY (TEST)" };
static int have_reclate(void) { return &dpl_rec_late != NULL; }
static void ap_reclate(int v, int changed)
{
    static int applied = -1;
    if (!changed && applied == v) return;
    dpl_rec_late = v < 0 ? 0 : v > 2 ? 2 : v;
    applied = v;
}
/* gxm45 (GPU-backend session, 11-17; R449, #8b): LATE INDICES - gxm/recside.inc dpl_rec_lidx (int, initializer 0 = this row's
 * default). 1: an indexed draw's record keeps the guest index pointer, and the render thread reads the indices (resolve_inputs,
 * the GXM direct copy) instead of the draw core's copy (deferred inputs only; not with DRAW MERGE, a quad list or a user-pointer
 * draw). 2 = VERIFY: copied as before and compared on the render thread ("[fail] late indices (verify)" lines). Applied when the
 * row changes (and once at boot), so rtrig reclidx= holds. SAVED, like reclate. */
extern int dpl_rec_lidx __attribute__((weak));
static const char *const k_reclidx_l[] = { "OFF", "ON", "VERIFY (TEST)" };
static int have_reclidx(void) { return &dpl_rec_lidx != NULL; }
static void ap_reclidx(int v, int changed)
{
    static int applied = -1;
    if (!changed && applied == v) return;
    dpl_rec_lidx = v < 0 ? 0 : v > 2 ? 2 : v;
    applied = v;
}
/* gxm11 (draw merging, gxm/merge.inc): a draw with the same state and constants as the one before joins its record
 * (0 off, 1 on, 2 verify: the merged draws checked pixel by pixel after each frame, a test mode with a lower fps).
 * Applied when the row changes (and once at boot), so rtrig merge= holds. */
extern int dpl_draw_merge __attribute__((weak));
/* gxm15: the vertex stream hashes' prefetch (dpl_render_vgl.c vc_hash / vc_sample / tex_hash; the same hashes either way).
 * Applied when the row changes (and once at boot), so rtrig vchashpf= holds. */
extern int dpl_vc_hash_pf __attribute__((weak));
static int have_vchashpf(void) { return &dpl_vc_hash_pf != NULL; }
static void ap_vchashpf(int v, int changed)
{
    static int applied = -1;
    if (!changed && applied == v) return;
    dpl_vc_hash_pf = v != 0;
    applied = v;
}
/* gxm17: the vertex cache when the GPU RAM heap is full (gxm/vcache2.inc): the CDRAM fallback (default off until the
 * device A/B) and the quiet short path (one log line a burst, rate-limited walks). Applied when the row changes (and
 * once at boot), so rtrig vccdram= / vcquiet= hold. */
extern int dpl_vc_cdram __attribute__((weak));
extern int dpl_vc_short_quiet __attribute__((weak));
static int have_vccdram(void) { return &dpl_vc_cdram != NULL; }
static int have_vcquiet(void) { return &dpl_vc_short_quiet != NULL; }
static void ap_vccdram(int v, int changed)
{
    static int applied = -1;
    if (!changed && applied == v) return;
    dpl_vc_cdram = v != 0;
    applied = v;
}
static void ap_vcquiet(int v, int changed)
{
    static int applied = -1;
    if (!changed && applied == v) return;
    dpl_vc_short_quiet = v != 0;
    applied = v;
}
/* gxm55 (GPU-backend session, 11-25; R458): RING OVERFLOW TO CDRAM - dpl_render_vgl.c dpl_repack_cdram (int, initializer
 * 1 = this row's default ON). ON: a vertex conversion the frame's 4 MB ring part refuses goes to CDRAM chunks instead
 * (16 MB of CDRAM kept free, at most 8 MB a frame; the 5 s RING OVERFLOW TO CDRAM line); OFF: as before gxm55, that draw
 * is dropped (the sky / HUD blink). Read at each refusal, so a change acts at once. SAVED; no rtrig key; no A/B ROW
 * entry (the coordinator 11-27, Q4). */
extern int dpl_repack_cdram __attribute__((weak));
static int have_ringcdram(void) { return &dpl_repack_cdram != NULL; }
static void ap_ringcdram(int v, int changed) { (void)changed; dpl_repack_cdram = v != 0; }
static const char *const k_merge_l[] = { "OFF", "ON", "VERIFY (TEST)", "INDEXED ONLY", "USER-POINTER ONLY" };   /* gxm16: 3 / 4 one class */
static int have_merge(void) { return &dpl_draw_merge != NULL; }
static void ap_merge(int v, int changed)
{
    static int applied = -1;
    if (!changed && applied == v) return;
    dpl_draw_merge = v < 0 ? 0 : v > 4 ? 4 : v;
    applied = v;
}
static const char *const k_rqwake_l[] = { "EVERY 32 DRAWS", "EVERY 64 DRAWS", "EVERY 128 DRAWS", "EVERY 256 DRAWS" };
static int have_rqwake(void) { return &dpl_rq_wake_every != NULL; }
static void ap_rqwake(int v, int changed)
{
    static int applied = -1;
    if (!changed && applied == v) return;
    dpl_rq_wake_every = 32 << (v < 0 ? 0 : v > 3 ? 3 : v);
    applied = v;
}
/* r301: the coordinator's 2026-10-23 night hand-offs, every one behind a switch, default OFF:
 * material R3 COMMIT VIEW + cut 2 BLOCK FAST (region), physics DR WRAPPERS / DR BEGIN (region), physics AGENTS PAR
 * (the traffic agents' walk on typed parts), recchain 22 + 23 VEH PAR / VEH PAR JOBS (the vehicle loop on parts) */
extern int dpl_commit_view __attribute__((weak)), dpl_block_fast __attribute__((weak)),
           dpl_drawrun_wrap __attribute__((weak)), dpl_drawrun_begin __attribute__((weak)),
           dpl_agents_par __attribute__((weak)), dpl_veh_par __attribute__((weak)), dpl_veh_par_jobs __attribute__((weak));
/* r309 (M6, decomp dpl_m6_ground.c): the world step's ground queries one stage ahead on core 1 */
extern int dpl_m6_ground __attribute__((weak)), dpl_m6_verify __attribute__((weak)), dpl_m6_s1_at __attribute__((weak));
static const char *const k_m6ground_l[] = { "OFF", "WORKER (CORE 1)", "INLINE (CHECK)" };
static const char *const k_m6s1_l[] = { "BROAD PHASE", "PAIRS PHASE" };
static int have_m6(void) { return &dpl_m6_ground != NULL; }
static void ap_m6ground(int v, int changed) { (void)changed; dpl_m6_ground = v < 0 ? 0 : v > 2 ? 2 : v; }
static void ap_m6verify(int v, int changed) { (void)changed; dpl_m6_verify = v != 0; }
static void ap_m6s1(int v, int changed) { (void)changed; dpl_m6_s1_at = v ? 2 : 1; }
/* r313 (the coordinator's 10-25 batch): M6 v2's purity check, M4 F4a's sky job, recchain's radd fix4 components,
 * physics_dv's direct row calls */
extern int dpl_m6_s1_pure __attribute__((weak));
static int have_m6pure(void) { return &dpl_m6_s1_pure != NULL; }
static void ap_m6pure(int v, int changed) { (void)changed; dpl_m6_s1_pure = v != 0; }
/* M6 v3 (2026-10-27): one ahead job a world step, and its worker */
extern int dpl_m6_s1_step __attribute__((weak));
extern unsigned dpl_m6_worker __attribute__((weak));
static const char *const k_m6worker_l[] = { "W0 (CORE 3)", "W1 (CORE 1)", "W2 (CORE 2)" };
static int have_m6v3(void) { return &dpl_m6_s1_step != NULL; }
static void ap_m6step(int v, int changed) { (void)changed; dpl_m6_s1_step = v != 0; }
static void ap_m6worker(int v, int changed) { (void)changed; if (&dpl_m6_worker) dpl_m6_worker = v < 0 ? 0u : v > 2 ? 2u : (unsigned)v; }
extern int dpl_f4_sky __attribute__((weak));
extern unsigned dpl_f4_sky_worker __attribute__((weak));
static const char *const k_f4worker_l[] = { "WORKER 0", "WORKER 1", "WORKER 2" };
static int have_f4sky(void) { return &dpl_f4_sky != NULL; }
static void ap_f4sky(int v, int changed) { (void)changed; dpl_f4_sky = v != 0; }
static void ap_f4worker(int v, int changed) { (void)changed; if (&dpl_f4_sky_worker) dpl_f4_sky_worker = v < 0 ? 0u : v > 2 ? 2u : (unsigned)v; }
extern int dpl_radd_comp __attribute__((weak));
static int have_raddcomp(void) { return &dpl_radd_comp != NULL; }
static void ap_raddcomp(int v, int changed) { (void)changed; dpl_radd_comp = v != 0; }
extern int dpl_radd_night4000 __attribute__((weak));   /* P2 (11-21) NIGHT RECORDS NATIVE: dpl_radd_native_hle.c, default 0 from R458 */
static int have_night4000(void) { return have_raddcomp() && &dpl_radd_night4000 != NULL; }
static const char *const k_night4000_l[] = { "OFF", "JOB ONLY", "JOB + SERIAL" };   /* P2 (11-25) r3 */
static void ap_night4000(int v, int changed) { (void)changed; dpl_radd_night4000 = v < 0 ? 0 : v > 2 ? 2 : v; }
extern int dpl_radd_partk __attribute__((weak));   /* recchain B4 (11-26): PART CHECKS FAST, dpl_radd_native_hle.c / dpl_radd_kpart_hle.c, default 0 */
static int have_partk(void) { return &dpl_radd_partk != NULL; }
static void ap_partk(int v, int changed) { (void)changed; dpl_radd_partk = v != 0; }
/* gxm51 (GPU-backend session, 11-22; R455, option C): BOUNDS DROP - dpl_render_vgl.c dpl_bounds_drop (int, initializer 1 =
 * this row's default). On the render thread, right after a draw's inputs are made (exec_draw), a draw whose vertex box -
 * the position input's min / max over the vertex cache entry it uses - lies wholly outside the game frame on one side, or
 * wholly behind the eye, under its own position transform and GXM's viewport is not drawn (gxm/bounds_test.h, the rule
 * Material's raster gate checked: 0 FAIL). Never dropped: other targets, points / lines, programs not LINEAR in the map,
 * packed positions, boxes not made, and (gxm53 rev 3) every draw while the frame's latched viewport halves are the
 * integer ones: BOUNDS DROP stands down while xgl_vp_live is 0, including before the first swap. 2 = COUNT: tested
 * and counted, drawn (README_gxm51: the A/B arm, the same test cost). gxm51 rev 2 latches dpl_bounds_drop once a draw,
 * at the top of exec_draw (bd_draw_begin: the latch g_bd_on and g_bd_ok = 0, both unconditional), so a change acts at
 * the next draw; the 5 s render line "BOUNDS DROP d (drop|COUNT): ...". No rtrig key: this row is its only setter.
 * SAVED. The A/B ROW entry is DROP / OFF (the coordinator 11-22 Q1, the net effect): gxm51 rev 2's per-draw latch makes
 * its 0 crossing safe (a 0 -> nonzero flip never meets an earlier draw's flag or entries). */
extern int dpl_bounds_drop __attribute__((weak));
static const char *const k_bdrop_l[] = { "OFF", "ON", "COUNT (TEST)" };
static int have_boundsdrop(void) { return &dpl_bounds_drop != NULL; }
static void ap_boundsdrop(int v, int changed) { (void)changed; dpl_bounds_drop = v < 0 ? 0 : v > 2 ? 2 : v; }
/* gxm85 WOULD-DROP TIME (GPU backend, 12-16; ADD96 BA121): dpl_render_vgl.c's int dpl_bd_wdtime (initializer 0 = this row's default). With BOUNDS
 * DROP 2 (COUNT) the render thread times 1 in 8 of the draws it would drop, from the bounds test to the draw's end (what a drop saves on
 * core 1); the 5 s line "BOUNDS DROP WOULD-DROP TIME". Changes no picture. A plain extern: dpl_render_vgl.c is in every eboot. */
extern int dpl_bd_wdtime;
static int have_bdwdtime(void) { return 1; }
static void ap_bdwdtime(int v, int changed) { (void)changed; dpl_bd_wdtime = v != 0; }
/* gxm89 REFERENCED BOX (GPU backend, 12-16; ADD96 BA162): dpl/gxm/refbox.inc's int dpl_bd_refbox (initializer 0 = this row's default).
 * With BOUNDS DROP on, a draw its vertex box keeps is tested again with the box over the vertices its indices name (exact; cached frame to
 * frame with a copy of the indices). 1 drops what that proves off screen, 2 (COUNT) only counts it. The 5 s line "REFERENCED BOX".
 * A plain extern: dpl_render_vgl.c is in every eboot. */
extern int dpl_bd_refbox;
static void ap_bdrefbox(int v, int changed) { (void)changed; dpl_bd_refbox = v < 0 ? 0 : v > 2 ? 2 : v; }
extern int dpl_phys_devirt __attribute__((weak));
static int have_physdv(void) { return &dpl_phys_devirt != NULL; }
static void ap_physdv(int v, int changed) { (void)changed; dpl_phys_devirt = v != 0; }
extern int dpl_query_devirt __attribute__((weak));   /* r316 (material qdv) */
extern int dpl_skyenv_typed __attribute__((weak));   /* P2 (10-30): the sky / time-of-day update's rows (dpl_lod_skyenv_hle.c) */
static int have_skytyped(void) { return &dpl_skyenv_typed != NULL; }
static void ap_skytyped(int v, int changed) { (void)changed; dpl_skyenv_typed = v != 0; }
extern uint32_t dpl_skyenv_timing __attribute__((weak));   /* P2 (10-30): their timers (the copies' too) */
static int have_skytime(void) { return &dpl_skyenv_timing != NULL; }
static void ap_skytime(int v, int changed) { (void)changed; dpl_skyenv_timing = v != 0; }
extern int dpl_carv_typed __attribute__((weak));   /* M4 (10-30): CAR VISUAL TYPED, the per-car visual unit (dpl_lod_carv_hle.c) */
static int have_carvtyped(void) { return &dpl_carv_typed != NULL; }
static void ap_carvtyped(int v, int changed) { (void)changed; dpl_carv_typed = v != 0; }
extern uint32_t dpl_carv_timing __attribute__((weak));   /* M4 (10-30): its timers (the copy's too) */
static int have_carvtime(void) { return &dpl_carv_timing != NULL; }
static void ap_carvtime(int v, int changed) { (void)changed; dpl_carv_timing = v != 0; }
static int have_querydv(void) { return &dpl_query_devirt != NULL; }
static void ap_querydv(int v, int changed) { (void)changed; dpl_query_devirt = v != 0; }
extern void (*dpl_f4_log)(const char *line) __attribute__((weak));
extern void (*dpl_member_rows_log)(const char *line) __attribute__((weak));   /* material (12-14, MA-22): MEMBER ROWS' [fail] line */
static void f4_log(const char *line) { xk_os_log("%s\n", line); }   /* its lines come without the newline (as M6's) */
extern void (*dpl_box_log)(const char *line) __attribute__((weak));   /* r331: the box memo's VERIFY [fail] lines */
extern void (*dpl_vehjob_log)(const char *line) __attribute__((weak));   /* P2 (11-05): VEHICLE JOB LATE JOIN's watchdog [fail] line */
extern void (*dpl_fast_shadows_log)(const char *line) __attribute__((weak));   /* R456 (11-23): FAST SHADOWS' [fail] line */
__attribute__((constructor)) static void f4_hooks(void)
{
    if (&dpl_f4_log) dpl_f4_log = f4_log;
    if (&dpl_member_rows_log) dpl_member_rows_log = f4_log;   /* material (12-14, MA-22) */
    if (&dpl_fast_shadows_log) dpl_fast_shadows_log = f4_log;   /* R456 (port, 11-23): FAST SHADOWS */
    if (&dpl_box_log) dpl_box_log = f4_log;
    if (&dpl_vehjob_log) dpl_vehjob_log = f4_log;
}
extern void (*dpl_fixdt_log)(const char *line) __attribute__((weak));   /* E5 FIXED DT: the [fixdt] REPLAY CHECK lines (ON only, every 150 frames) */
__attribute__((constructor)) static void fixdt_hooks(void) { if (&dpl_fixdt_log) dpl_fixdt_log = f4_log; }
extern void (*dpl_n14_log)(const char *line) __attribute__((weak));   /* R450 (port, 11-17): N14's [fail] n14: lines (stale, foreign, overlap, table full) */
__attribute__((constructor)) static void n14_hooks(void) { if (&dpl_n14_log) dpl_n14_log = f4_log; }
/* r311 (the batch, all default OFF): the coordinator's REBASE ON CORE 2 (dpl_lod_offload_hle.c: the records' rebase at
 * the region's start, layout (a) only) and M7 option 2 (decomp dpl_m7_ai.c + dpl/dpl_m7.c: the traffic AI one tick
 * late on its own core, NOT EXACT) */
extern uint32_t dpl_offload_rebase_rt __attribute__((weak));
static int have_rebasert(void) { return &dpl_offload_rebase_rt != NULL; }
static void ap_rebasert(int v, int changed) { (void)changed; dpl_offload_rebase_rt = v != 0; }
extern int dpl_rebase_fast __attribute__((weak));   /* M4 B1 (11-11): src/dpl_lod_offload_hle.c, default 0 */
static int have_rbfast(void) { return &dpl_rebase_fast != NULL; }
static void ap_rbfast(int v, int changed) { (void)changed; dpl_rebase_fast = v; }
static const char *const k_rbfast_l[] = { "REFERENCE", "FAST" };
extern int dpl_shader_async __attribute__((weak));
static int have_shasync(void) { return &dpl_shader_async != NULL; }
static void ap_shasync(int v, int changed) { (void)changed; dpl_shader_async = v != 0; }
extern int dpl_m7_ai_lag __attribute__((weak)), dpl_m7_ai_core __attribute__((weak)), dpl_m7_ai_learn __attribute__((weak));
static const char *const k_m7core_l[] = { "CORE 3", "CORE 1", "CORE 2" };   /* (M7 v3.4: + core 2) */
static int have_m7(void) { return &dpl_m7_ai_lag != NULL; }
static void ap_m7lag(int v, int changed) { (void)changed; dpl_m7_ai_lag = v != 0; }
static void ap_m7core(int v, int changed) { (void)changed; dpl_m7_ai_core = v == 2 ? 2 : v ? 1 : 3; }
static void ap_m7learn(int v, int changed) { (void)changed; dpl_m7_ai_learn = v != 0; }
extern int dpl_m7_ai_fork_early __attribute__((weak)), dpl_m7_ai_timers __attribute__((weak));   /* (M7 v3.3) */
static int have_m7early(void) { return &dpl_m7_ai_fork_early != NULL; }
static void ap_m7early(int v, int changed) { (void)changed; dpl_m7_ai_fork_early = v != 0; }
static void ap_m7timers(int v, int changed) { (void)changed; dpl_m7_ai_timers = v != 0; }
extern int dpl_m7_ai_keep_maps __attribute__((weak)), dpl_m7_ai_snap_quiet __attribute__((weak));   /* (M7 v3.4) */
static int have_m7v34(void) { return &dpl_m7_ai_keep_maps != NULL; }
static void ap_m7keep(int v, int changed) { (void)changed; dpl_m7_ai_keep_maps = v != 0; }
static void ap_m7quiet(int v, int changed) { (void)changed; dpl_m7_ai_snap_quiet = v != 0; }
/* r3xx (recchain: decomp dpl_tick2w.c + dpl/dpl_tick2w_port.c, both default OFF): the second tick's light slots run
 * ahead on a worker and kept at their own slots (EXACT), and the entity loop + world step as one job one tick late
 * (NOT EXACT: 1 form (a*), needs the write-stamp build; 2 form (a) trap and learn); their workers (AUTO: G on worker
 * 0 / core 3, worker 2 / core 2 in the inline build; the physics on worker 1 / core 1) */
extern int dpl_group_g __attribute__((weak)), dpl_group_g_worker __attribute__((weak));
extern int dpl_phys_lag __attribute__((weak)), dpl_phys_lag_worker __attribute__((weak));
extern void dpl_tick2w_port_apply(void) __attribute__((weak));
static const char *const k_t2worker_l[] = { "AUTO", "WORKER 0", "WORKER 1", "WORKER 2" };
static const char *const k_physlag_l[] = { "OFF", "ON (A*)", "ON (A) TRAP AND LEARN", "ON (C) CHECKED", "ON (C) LAND CHANGED" };
static int have_groupg(void) { return &dpl_group_g != NULL && dpl_tick2w_port_apply; }
static int have_physlag(void) { return &dpl_phys_lag != NULL && dpl_tick2w_port_apply; }
static void ap_groupg(int v, int changed) { (void)changed; dpl_group_g = v != 0; dpl_tick2w_port_apply(); }
static void ap_groupgw(int v, int changed) { (void)changed; dpl_group_g_worker = v - 1; }
static void ap_physlag(int v, int changed) { (void)changed; dpl_phys_lag = v < 0 ? 0 : v > 4 ? 4 : v; dpl_tick2w_port_apply(); }   /* v4: 3 / 4 form (c) */
static void ap_physlagw(int v, int changed) { (void)changed; dpl_phys_lag_worker = v - 1; }
/* r312 (physics F1, NOT EXACT): the vehicle manager's listed cars as one job on worker 0 (core 3), their records placed
 * after the update's others; VEH PAR and VEH NATIVE apply as off while it is on (their rows above) */
extern int dpl_vehjob_draws __attribute__((weak));
static int have_vehjob(void) { return &dpl_veh_job != NULL; }
static void ap_vehjob(int v, int changed)
{
    dpl_veh_job = v != 0;
    if (changed && v) {                               /* VEH PAR / VEH NATIVE off now (their rows re-apply each frame too) */
        if (&dpl_veh_par) dpl_veh_par = 0;
        if (&dpl_veh_native) dpl_veh_native = 0;
    }
}
static int have_vehjobdraws(void) { return &dpl_vehjob_draws != NULL; }
/* r331 batch 3 (switches default off; NOT EXACT ones say so): physics D1 + L2 (dpl_physics_doless.c), F1 parts,
 * material D4 + the box memo (their menu_rows_*.txt) */
extern int dpl_ai_far_rate __attribute__((weak)), dpl_traffic_ring __attribute__((weak)), dpl_vehjob_parts __attribute__((weak));
static int have_farrate(void) { return &dpl_ai_far_rate != NULL; }
static void ap_farrate(int v, int changed) { (void)changed; dpl_ai_far_rate = v != 0; }
extern int dpl_ped_far_rate __attribute__((weak));   /* P2 (10-30): D7, the pedestrian update's row (dpl_lod_pedfar.c) */
static const char *const k_pedfar_l[] = { "OFF", "RATE 2", "RATE 2+4" };
static int have_pedfar(void) { return &dpl_ped_far_rate != NULL; }
static void ap_pedfar(int v, int changed) { (void)changed; dpl_ped_far_rate = v < 0 ? 0 : v > 2 ? 2 : v; }
extern uint32_t dpl_pedfar_timing __attribute__((weak));   /* P2 (10-30): the off path's copy timers (dpl_lod_pedfarc_hle.c) */
static int have_pedfart(void) { return &dpl_pedfar_timing != NULL; }
static void ap_pedfart(int v, int changed) { (void)changed; dpl_pedfar_timing = v != 0; }
extern int dpl_ped_typed __attribute__((weak));   /* P2 (10-30): PEDESTRIANS TYPED, a mode of the same row (dpl_lod_pedfar.c) */
static int have_pedtyped(void) { return &dpl_ped_typed != NULL; }
static void ap_pedtyped(int v, int changed) { (void)changed; dpl_ped_typed = v != 0; }
extern int dpl_litter_density __attribute__((weak));   /* material (10-30): LITTER DENSITY (dpl_material_litterd.c) */
static const char *const k_litter_l[] = { "100%", "75%", "50%", "25%" };
static int have_litter(void) { return &dpl_litter_density != NULL; }
static void ap_litter(int v, int changed) { (void)changed; dpl_litter_density = v < 0 ? 0 : v > 3 ? 3 : v; }
extern uint32_t dpl_litter_timing __attribute__((weak));   /* material (10-30): its counters for the 5 s line */
static int have_littert(void) { return &dpl_litter_timing != NULL; }
static void ap_littert(int v, int changed) { (void)changed; dpl_litter_timing = v != 0; }
/* M6 (11-11): LITTER VIEW CULL (dpl_m6_oncecull.c) - the litter the view cannot see adds no draw records */
extern int dpl_m6_once_cull __attribute__((weak));
extern uint32_t dpl_m6_once_tested __attribute__((weak)), dpl_m6_once_culled __attribute__((weak));
static int have_oncecull(void) { return &dpl_m6_once_cull != NULL; }
static void ap_oncecull(int v, int changed) { (void)changed; dpl_m6_once_cull = v != 0; }
/* M6 (11-15): PER-PART CAR CULL (dpl_m6_partcull.c) - a car part the view cannot see (nor its shadow volume) adds no draw records */
extern int dpl_m6_part_cull __attribute__((weak));
static int have_partcull(void) { return &dpl_m6_part_cull != NULL; }
static void ap_partcull(int v, int changed) { (void)changed; dpl_m6_part_cull = v != 0; }
extern int dpl_debris_density __attribute__((weak));   /* material (10-30): DEBRIS DENSITY (dpl_material_debrisd.c) */
static int have_debris(void) { return &dpl_debris_density != NULL; }
static void ap_debris(int v, int changed) { (void)changed; dpl_debris_density = v < 0 ? 0 : v > 3 ? 3 : v; }
extern uint32_t dpl_debris_timing __attribute__((weak));   /* material (10-30): its counters for the 5 s line */
static int have_debrist(void) { return &dpl_debris_timing != NULL; }
static void ap_debrist(int v, int changed) { (void)changed; dpl_debris_timing = v != 0; }
extern int dpl_ray_typed __attribute__((weak));   /* material (10-30): RAY TYPED (dpl_material_ray_hle.c) */
static int have_raytyped(void) { return &dpl_ray_typed != NULL; }
static void ap_raytyped(int v, int changed) { (void)changed; dpl_ray_typed = v != 0; }
extern int dpl_io_bigcache __attribute__((weak));   /* material (10-30): BIG READ CACHE (vita/xk_os_vita_dpl.c) */
static int have_bigcache(void) { return &dpl_io_bigcache != NULL; }
static void ap_bigcache(int v, int changed) { (void)changed; dpl_io_bigcache = v != 0; }
/* material (11-03): PROPS (dpl_props0_hle.c, dpl_prophit_hle.c). 0 OFF, 1 NO PROPS (the saved 1 of the old switch), 2 VANISH WHEN HIT, 3 NO PROPS KEEP TREES (11-04). NOT EXACT when on.
   NO PROPS: hides at the next frame; leaving it, the hidden stay until the next area load or restart. VANISH WHEN HIT: from the next hit, both ways */
static const char *const k_props0_l[] = { "OFF", "NO PROPS", "VANISH WHEN HIT", "NO PROPS, KEEP TREES", "REACT, LIMIT" };
extern int dpl_props0 __attribute__((weak));
extern uint32_t dpl_props0_applies __attribute__((weak)), dpl_props0_hidden __attribute__((weak));
extern uint32_t dpl_props0_vanished __attribute__((weak)), dpl_props0_kept __attribute__((weak));
/* material (11-04): value 4, REACT, LIMIT: props stand and are hit as at OFF; at most N loose, each T seconds of game time. NOT EXACT */
extern int dpl_props0_react_n __attribute__((weak)), dpl_props0_react_t __attribute__((weak)), dpl_props0_react_reset __attribute__((weak));
extern uint32_t dpl_props0_react_made __attribute__((weak)), dpl_props0_react_capped __attribute__((weak)), dpl_props0_react_timed __attribute__((weak)), dpl_props0_react_exempt __attribute__((weak)), dpl_props0_react_held __attribute__((weak)), dpl_props0_react_par __attribute__((weak));
static int have_props0r(void) { return &dpl_props0_react_n != NULL; }
static void ap_props0n(int v, int changed) { (void)changed; dpl_props0_react_n = v; }
static void ap_props0t(int v, int changed) { (void)changed; dpl_props0_react_t = v; }
static int have_props0(void) { return &dpl_props0 != NULL; }
static void ap_props0(int v, int changed) { if (changed && &dpl_props0_react_reset) dpl_props0_react_reset = 1; dpl_props0 = v; }
/* material (11-11): PIECES TEST FIRST (decomp dpl_props_piecegate.c, the row DplT0019E500Timed): a smashed prop's pieces
 * (0x19E500, the props manager's draw 0x19BBD0) run their view test before their draw work; culled ones skip it. EXACT
 * (core 0, the frames after a smash). Default 0 until a device A/B; the initializer is 0 too. */
extern int dpl_piece_first __attribute__((weak));
extern uint32_t dpl_piece_calls __attribute__((weak)), dpl_piece_culled __attribute__((weak));
static int have_piecefirst(void) { return &dpl_piece_first != NULL; }
static void ap_piecefirst(int v, int changed) { (void)changed; dpl_piece_first = v != 0; }
/* P2 (11-12): BOX REJECT (decomp dpl_boxreject_hle.c + the typed pair unit dpl_narrow_hle.c, the row DplNp1E320): the world
 * step's sub-box box tests 0x18450 -> 0x188F0 run a face-axes test first; separated pairs skip 0x2F0E0's test (their set-up
 * runs as ever). EXACT (core 0; the prologue's bunched-car spike). Default ON since 11-13 (the R440 prologue A/B); the
 * initializer is 1 too. */
extern int dpl_boxreject __attribute__((weak));
extern uint32_t dpl_boxreject_calls __attribute__((weak)), dpl_boxreject_rejected __attribute__((weak));
static int have_boxreject(void) { return &dpl_boxreject != NULL; }
static void ap_boxreject(int v, int changed) { (void)changed; dpl_boxreject = v != 0; }
/* P2 (11-14): REJECT SKIPS THE CALL (decomp dpl_boxreject_hle.c + dpl_narrow_hle.c v3): with BOX REJECT on, a separated pair's
 * call 0x188F0 is not made at all unless it is its sub-box loop's last (the next call box-box); the call's lasting effects are
 * made instead. EXACT (core 0). Acts only with BOX REJECT on. Default 0 until a device A/B; the initializer is 0 too. */
extern int dpl_boxrej_skipcall __attribute__((weak));
static int have_boxskip(void) { return have_boxreject() && &dpl_boxrej_skipcall != NULL; }
static void ap_boxskip(int v, int changed) { (void)changed; dpl_boxrej_skipcall = v != 0; }
/* P2 (11-15): WHEEL RAYS TYPED (decomp dpl_physics_sweep_hle.c, the row on 0x18AF0): the sweep query's narrow test - every car's
 * wheel rays against the bodies near it, the static body's in the prologue crossing - in typed C (ssa.py), or its verbatim copy.
 * EXACT (core 0). Default 1 = the initializer. */
extern int dpl_sweep_typed __attribute__((weak));
static int have_sweeptyped(void) { return &dpl_sweep_typed != NULL; }
static void ap_sweeptyped(int v, int changed) { (void)changed; dpl_sweep_typed = v != 0; }
/* recchain (11-04): 60 HZ GAME TICKS (dpl_tick60_hle.c). NOT EXACT when on; exact when off. Read once, at the first menu pass (frame 1, before any level);
 * a change in the menu is only saved and takes effect at the next start, so a switch never meets live tick stamps. In k_boot_apply so that the first
 * pass always reaches this, off too: `changed` cannot tell the first pass (options_load leaves .was at the default). */
extern void dpl_tick60_boot(int v) __attribute__((weak));
extern int dpl_tick60 __attribute__((weak));
extern uint32_t dpl_tick60_boot_ticks __attribute__((weak)), dpl_tick60_boot_world __attribute__((weak));
static int have_tick60(void) { return dpl_tick60_boot != NULL; }
/* R446 (port, 11-16; recchain staged_realtime): REAL-TIME GAME SPEED (src/dpl_tick60_hle.c dpl_realtime, read by the main loop each
 * pass): ON moves the render timer's draw to the pass's end and drops lateness beyond one period, so game time keeps up with real time
 * down to 10 fps (MAX CATCH-UP 0.10). NOT EXACT; inert under FIXED DT (in the code, and refused here). SAVED: a play preference. */
extern int dpl_realtime __attribute__((weak));
static int have_realtime(void) { return &dpl_realtime != NULL; }
static void ap_realtime(int v, int changed) { (void)changed; dpl_realtime = v != 0; }
static void ap_tick60(int v, int changed)
{
    static int first = 1, last;
    (void)changed;
    if (first) {
        first = 0; last = v;
        dpl_tick60_boot(v);
        if (v) MLOG("tick60: on at frame 1: game ticks so far %u, world %08X (expected few, and 00000000)\n", dpl_tick60_boot_ticks, dpl_tick60_boot_world);
    } else if (v != last) {   /* opts_apply calls this every frame while the value is off its default */
        last = v;
        MLOG("tick60: saved as %d, takes effect at the next start (running at %d)\n", v, dpl_tick60);
    }
}
/* material (11-03): NO DISTANT CITY (dpl_nofarcity_hle.c). NOT EXACT when on; exact when off. Takes effect at the next frame's update, both ways */
extern int dpl_no_far_city __attribute__((weak));
extern uint32_t dpl_no_far_city_applies __attribute__((weak)), dpl_no_far_city_hidden __attribute__((weak));
static int have_nofarcity(void) { return &dpl_no_far_city != NULL; }
static void ap_nofarcity(int v, int changed) { (void)changed; dpl_no_far_city = v != 0; }
/* material (11-02): ASYNC ARCHIVE READS (dpl_asyncrd.c). A worker writes the read's buffer while the game runs, so reads
 * stay synchronous while any of these rows is on (README: each entry's reason): they copy, compare, merge or protect
 * guest memory, or run guest code on workers unchecked. f4sky is not listed: a job on the live table, no compare, it
 * never reaches the file code. A new row that snapshots guest memory goes in this list. */
extern int dpl_async_reads __attribute__((weak));
extern void dpl_asyncrd_frame(const char *blocked) __attribute__((weak));
static int have_asyncrd(void) { return &dpl_async_reads != NULL; }
static void ap_asyncrd(int v, int changed) { (void)changed; dpl_async_reads = v != 0; }
/* material (10-30, K5a-c of the kubridge plan): debug toggles on the MMU (dpl_mmu_debug.c; kubridge + the K1 arena) */
extern int dpl_mmu_watch __attribute__((weak)), dpl_mmu_image __attribute__((weak)), dpl_mmu_stack __attribute__((weak));
static int have_mmuwatch(void) { return &dpl_mmu_watch != NULL; }
static void ap_mmuwatch(int v, int changed) { (void)changed; dpl_mmu_watch = v != 0; }
extern int dpl_arena_1mb __attribute__((weak));   /* m3 (11-02): dpl_main.c reads the saved row at boot */
static int have_arena1mb(void) { return &dpl_arena_1mb != NULL; }
static void ap_arena1mb(int v, int changed) { (void)changed; dpl_arena_1mb = v != 0; }
static void ap_mmuimage(int v, int changed) { (void)changed; dpl_mmu_image = v != 0; }
static void ap_mmustack(int v, int changed) { (void)changed; dpl_mmu_stack = v != 0; }
/* R443 (port, 11-15): THREAD DETAIL (dpl_cores.c dpl_thrinfo): every 5 s with the cores line, each thread's run time, core
 * moves, preempts and releases, the threads made outside dpl_cores_create (its sceKernelCreateThread wrap) and an
 * "unwatched" figure a core. Logging only; read at the next 5 s report */
extern int dpl_thrinfo __attribute__((weak));
static int have_thrinfo(void) { return &dpl_thrinfo != NULL; }
static void ap_thrinfo(int v, int changed) { (void)changed; dpl_thrinfo = v != 0; }
extern int dpl_ai_far_replan __attribute__((weak));
static int have_farreplan(void) { return &dpl_ai_far_replan != NULL; }
static void ap_farreplan(int v, int changed) { (void)changed; dpl_ai_far_replan = v != 0; }
extern int dpl_ai_far_replan_from __attribute__((weak));   /* physics D6 v2 (11-11): where FAR CARS RE-PLAN LESS starts */
static int have_farfrom(void) { return &dpl_ai_far_replan_from != NULL; }
static void ap_farfrom(int v, int changed) { (void)changed; dpl_ai_far_replan_from = v; }
extern int dpl_tick60_near_traffic __attribute__((weak));   /* physics tick60 rev h (11-11): near rails traffic at the 120 Hz cadence */
static int have_nearfull(void) { return &dpl_tick60_near_traffic != NULL; }
static void ap_nearfull(int v, int changed) { (void)changed; dpl_tick60_near_traffic = v != 0; }
extern int dpl_tick60_walk_gate __attribute__((weak));      /* physics tick60 rev h (e) (11-11): in-vehicle agents' walk at the 120 Hz cadence */
static int have_walkgate(void) { return &dpl_tick60_walk_gate != NULL; }
static void ap_walkgate(int v, int changed) { (void)changed; dpl_tick60_walk_gate = v != 0; }
extern int dpl_tick60_walk_near __attribute__((weak));      /* physics tick60 rev k (11-12): the walk at the 120 Hz cadence for cars within 30 m */
static int have_walknear(void) { return &dpl_tick60_walk_near != NULL; }
static void ap_walknear(int v, int changed) { (void)changed; dpl_tick60_walk_near = v != 0; }
extern int dpl_tick60_lights __attribute__((weak));        /* recchain tick60 rev j (a) (11-12): the traffic lights' clock at the 120 Hz rate */
static int have_lights60(void) { return &dpl_tick60_lights != NULL; }
static void ap_lights60(int v, int changed) { (void)changed; dpl_tick60_lights = v != 0; }
extern int dpl_tick60_triggers __attribute__((weak));      /* recchain tick60 rev j (b) (11-12): switch / pickup / impact triggers at the 120 Hz rate */
static int have_trig60(void) { return &dpl_tick60_triggers != NULL; }
static void ap_trig60(int v, int changed) { (void)changed; dpl_tick60_triggers = v != 0; }
extern int dpl_tick60_chasehist __attribute__((weak));     /* recchain tick60 rev l (a) (11-13): the chase AI's target history at the 120 Hz spacing */
static int have_chase60(void) { return &dpl_tick60_chasehist != NULL; }
static void ap_chase60(int v, int changed) { (void)changed; dpl_tick60_chasehist = v != 0; }
extern int dpl_tick60_chasetime __attribute__((weak));     /* recchain tick60 rev l (b) (11-13): the chase AI's hold countdown and age at the 120 Hz rate */
static int have_chaset60(void) { return &dpl_tick60_chasetime != NULL; }
static void ap_chaset60(int v, int changed) { (void)changed; dpl_tick60_chasetime = v != 0; }
extern int dpl_tick60_cops __attribute__((weak));          /* recchain cop60 (11-21): the police code's per-tick amounts and tick counts at the 120 Hz rate */
extern void dpl_tick60_cop_sync(void) __attribute__((weak)); /* decomp dpl_tick60_hle.c: writes them (60 Hz on), nothing per tick */
static int have_cop60(void) { return &dpl_tick60_cops != NULL && dpl_tick60_cop_sync != NULL; }
static void ap_cop60(int v, int changed) { (void)changed; dpl_tick60_cops = v != 0; dpl_tick60_cop_sync(); }
extern int dpl_tick60_copeval __attribute__((weak));       /* recchain cop60 package 2 (11-21): the police tick's evaluation at the 120 Hz rate (dpl_recchain_police_hle.c) */
static int have_cop60eval(void) { return &dpl_tick60_copeval != NULL; }
static void ap_cop60eval(int v, int changed) { (void)changed; dpl_tick60_copeval = v != 0; }
extern int dpl_vol2s;                                       /* coordinator + GPU backend (12-24, BA433): SHADOW SHAPES IN ONE PASS (dpl_vol2s_hle.c, dpl_render_vgl.c gxm105) */
static void ap_vol2s(int v, int changed) { (void)changed; dpl_vol2s = v != 0; }
extern int dpl_chaselog __attribute__((weak));             /* recchain (12-24, RC-30): a line a game second for a mission's chased car (dpl_recchain_chaselog.c) */
static int have_chaselog(void) { return &dpl_chaselog != NULL; }
static void ap_chaselog(int v, int changed) { (void)changed; dpl_chaselog = v != 0; }
extern int dpl_weap60 __attribute__((weak));               /* recchain (12-24, RC-30): weapons fire and lose aim as at 120 Hz (dpl_recchain_weap60_hle.c) */
static int have_weap60(void) { return &dpl_weap60 != NULL; }
static void ap_weap60(int v, int changed) { (void)changed; dpl_weap60 = v != 0; }
extern int dpl_wait60 __attribute__((weak));               /* recchain (12-24, RC-30 D): mission nodes look, count and turn as often as at 120 Hz (dpl_recchain_wait60_hle.c) */
static int have_wait60(void) { return &dpl_wait60 != NULL; }
static void ap_wait60(int v, int changed) { (void)changed; dpl_wait60 = v != 0; }
extern int dpl_tick60_count __attribute__((weak));         /* coordinator (12-24, BA427): the race start's countdown lights at the 120 Hz times (dpl_recchain_count60_hle.c) */
static int have_count60(void) { return &dpl_tick60_count != NULL; }
static void ap_count60(int v, int changed) { (void)changed; dpl_tick60_count = v != 0; }
extern int dpl_tick60_fx __attribute__((weak));       /* recchain (12-12): the world effects at the Xbox's 60 steps a second (dpl_recchain_fx60_hle.c) */
static int have_fx60(void) { return &dpl_tick60_fx != NULL; }
static void ap_fx60(int v, int changed) { (void)changed; dpl_tick60_fx = v != 0; }
extern int dpl_inwalk __attribute__((weak));       /* recchain (12-11): the input walk 0x1DD8F0 and its callees as one native function (dpl_recchain_inwalk_hle.c) */
static int have_inwalk(void) { return &dpl_inwalk != NULL; }
static void ap_inwalk(int v, int changed) { (void)changed; dpl_inwalk = v != 0; }
extern int dpl_snd_idle __attribute__((weak));       /* recchain (12-12): the 3D sound pass 0x1D2DC0 (dpl_recchain_sndidle_hle.c) */
static int have_sndidle(void) { return &dpl_snd_idle != NULL; }
static void ap_sndidle(int v, int changed) { (void)changed; dpl_snd_idle = v != 0; }
extern int dpl_sndnat_native __attribute__((weak));   /* recchain (12-20, RC-21): the 3D sound pass 0x1D2DC0's voices by hand (dpl_recchain_sndnat_hle.c) */
static int have_sndnat(void) { return &dpl_sndnat_native != NULL; }
static void ap_sndnat(int v, int changed) { (void)changed; dpl_sndnat_native = v != 0; }
extern int dpl_pose_native __attribute__((weak));   /* recchain (12-20, RC-22): the bone passes' pose maths by hand (dpl_recchain_pose_hle.c) */
static int have_posenat(void) { return &dpl_pose_native != NULL; }
static void ap_posenat(int v, int changed) { (void)changed; dpl_pose_native = v != 0; }
extern int dpl_solver_native __attribute__((weak));   /* Physics (12-22, PH-33): the joint and contact solver of hit props by hand (dpl_solver_hle.c) */
static int have_solvnat(void) { return &dpl_solver_native != NULL; }
static void ap_solvnat(int v, int changed) { (void)changed; dpl_solver_native = v != 0; }
extern int dpl_boxes_native __attribute__((weak)), dpl_motion_native __attribute__((weak));   /* Physics (12-22, PH-33): which props touch (dpl_boxes_hle.c) and a moving body's step (dpl_motion_hle.c) by hand */
static int have_boxnat(void) { return &dpl_boxes_native != NULL; }
static void ap_boxnat(int v, int changed) { (void)changed; dpl_boxes_native = v != 0; }
static int have_motnat(void) { return &dpl_motion_native != NULL; }
static void ap_motnat(int v, int changed) { (void)changed; dpl_motion_native = v != 0; }
extern int dpl_sprnat_native __attribute__((weak));   /* recchain (12-21, RC-23): the sky, effect and flare sprites by hand (dpl_recchain_sprite_hle.c) */
static int have_sprnat(void) { return &dpl_sprnat_native != NULL; }
static void ap_sprnat(int v, int changed) { (void)changed; dpl_sprnat_native = v != 0; }
extern int dpl_cullnat_native __attribute__((weak));   /* recchain (12-22, RC-24): one object's whole cull by hand (dpl_recchain_cullnat_hle.c) */
static int have_cullall(void) { return &dpl_cullnat_native != NULL; }
static void ap_cullall(int v, int changed) { (void)changed; dpl_cullnat_native = v != 0; }
extern int dpl_pathnat_native __attribute__((weak));   /* recchain (12-22, RC-26): the cops' path search by hand (dpl_recchain_path_hle.c) */
static int have_pathnat(void) { return &dpl_pathnat_native != NULL; }
static void ap_pathnat(int v, int changed) { (void)changed; dpl_pathnat_native = v != 0; }
extern int dpl_ringclr_native __attribute__((weak));   /* recchain (12-22, RC-27): a hit's particle ring cleared by copies (dpl_recchain_ringclr_hle.c) */
static int have_ringclr(void) { return &dpl_ringclr_native != NULL; }
static void ap_ringclr(int v, int changed) { (void)changed; dpl_ringclr_native = v != 0; }
extern int dpl_fxglow_native __attribute__((weak));   /* recchain (12-23, RC-28): the street lights' and signals' glows by hand (dpl_recchain_fxglow_hle.c) */
static int have_fxglow(void) { return &dpl_fxglow_native != NULL; }
static void ap_fxglow(int v, int changed) { (void)changed; dpl_fxglow_native = v != 0; }
extern int dpl_ray_native __attribute__((weak));   /* material (12-22, MA-38): the ground-height ray 0x18BD50 by hand (dpl_material_raywalk_hle.c) */
static int have_raynat(void) { return &dpl_ray_native != NULL; }
static void ap_raynat(int v, int changed) { (void)changed; dpl_ray_native = v != 0; }
extern int dpl_part_native __attribute__((weak));       /* recchain (12-12): the particle corners 0x26C6F0 (dpl_rec_partnat_hle.c) */
static int have_partnat(void) { return &dpl_part_native != NULL; }
static void ap_partnat(int v, int changed) { (void)changed; dpl_part_native = v != 0; }
extern int dpl_road_native __attribute__((weak));       /* recchain (12-14): the chase driver's road map, rows 0x669F0 66DD0 668B0 67C30 (dpl_recchain_road_hle.c) */
static int have_road(void) { return &dpl_road_native != NULL; }
static void ap_road(int v, int changed) { (void)changed; dpl_road_native = v != 0; }
extern int dpl_water_native __attribute__((weak));       /* material (12-12): the river's waves 0x99540 as one native loop (dpl_lod_water_hle.c) */
static int have_water(void) { return &dpl_water_native != NULL; }
static void ap_water(int v, int changed) { (void)changed; dpl_water_native = v != 0; }
extern int dpl_mesh_native __attribute__((weak));        /* material (12-12): the vertex packer 0x26A0A0's fast part (dpl_lod_mesh_hle.c) */
static int have_meshn(void) { return &dpl_mesh_native != NULL; }
static void ap_meshn(int v, int changed) { (void)changed; dpl_mesh_native = v != 0; }
extern int dpl_sincos_native __attribute__((weak));        /* material (12-12): the sine and cosine rows 0x11050 / 0x11180, their short path (dpl_sincos_hle.c) */
static int have_sincos(void) { return &dpl_sincos_native != NULL; }
static void ap_sincos(int v, int changed) { (void)changed; dpl_sincos_native = v != 0; }
extern int dpl_emit_native __attribute__((weak));        /* material (12-12): the emitter step 0x128920 (dpl_recchain_emit_hle.c) */
static int have_emitn(void) { return &dpl_emit_native != NULL; }
static void ap_emitn(int v, int changed) { (void)changed; dpl_emit_native = v != 0; }
extern int dpl_ground_native __attribute__((weak));      /* material (12-12): the ground query 0x18BDE0 (dpl_ground_hle.c) */
static int have_groundn(void) { return &dpl_ground_native != NULL; }
static void ap_groundn(int v, int changed) { (void)changed; dpl_ground_native = v != 0; }
extern int dpl_search_native __attribute__((weak));      /* m6 (12-14, M6-19): the car search 0x13D00 (dpl_material_search_hle.c) */
static int have_searchn(void) { return &dpl_search_native != NULL; }
static void ap_searchn(int v, int changed) { (void)changed; dpl_search_native = v != 0; }
extern int dpl_csound_native __attribute__((weak));      /* m6 (12-14, M6-19): the contact sound look-up 0x138600 (dpl_m6_csound_hle.c) */
static int have_csoundn(void) { return &dpl_csound_native != NULL; }
static void ap_csoundn(int v, int changed) { (void)changed; dpl_csound_native = v != 0; }
extern int dpl_pairs_native __attribute__((weak));       /* m6 (12-14, M6-17): the world step's broad phase 0x1B5B0 and pair walk 0x178C0 (dpl_m6_pairs_hle.c) */
static int have_pairsn(void) { return &dpl_pairs_native != NULL; }
static void ap_pairsn(int v, int changed) { (void)changed; dpl_pairs_native = v != 0; }
extern int dpl_keysearch_native __attribute__((weak));   /* m6 (12-16, M6-26): the people animation's key search 0x1CB250 (dpl_m6_keysearch_hle.c) */
static int have_keysn(void) { return &dpl_keysearch_native != NULL; }
static void ap_keysn(int v, int changed) { (void)changed; dpl_keysearch_native = v != 0; }
extern int dpl_ds_fast __attribute__((weak));   /* Port (12-18, BA305): xd3d.c, the DirectSound buffer calls' short look-ups */
static int have_dsfast(void) { return &dpl_ds_fast != NULL; }
static void ap_dsfast(int v, int changed) { (void)changed; dpl_ds_fast = v != 0; }
extern int dpl_ws_split __attribute__((weak));   /* physics (12-18, PH-32 S1): the ground pass 0x12CB0's bodies split with a helper (dpl_lod_wssplit.c) */
static int have_wss(void) { return &dpl_ws_split != NULL; }
static void ap_wss(int v, int changed) { (void)changed; dpl_ws_split = v != 0; }
extern int dpl_ws_worker_order __attribute__((weak));   /* physics (12-18, BA287): the split's typed workers, low nibble first (wi + 1) */
extern const int dpl_ws_order_dflt __attribute__((weak)), dpl_ws_order_b __attribute__((weak));   /* (BA289: the driver's DPL_WS_ORDER_DFLT / _B, one source) */
static const char *const k_wsorder_l[] = { "WORKER 0 THEN 2", "WORKER 1" };
static int have_wsorder(void) { return &dpl_ws_worker_order != NULL && &dpl_ws_order_dflt != NULL && &dpl_ws_order_b != NULL; }
static void ap_wsorder(int v, int changed) { (void)changed; dpl_ws_worker_order = v == 1 ? dpl_ws_order_b : dpl_ws_order_dflt; }
extern int dpl_animnat_native __attribute__((weak));   /* recchain (12-17, RC-17): the bone pass's animation leaves 0x247280 / 0x248120 / 0x2481B0 (dpl_recchain_animnat_hle.c) */
static int have_animn(void) { return &dpl_animnat_native != NULL; }
static void ap_animn(int v, int changed) { (void)changed; dpl_animnat_native = v != 0; }
extern int dpl_phys236750_native __attribute__((weak));   /* physics (12-16, PH-31): the lane curve nearest-point search 0x236750 (dpl_physics_p236750.c) */
static int have_pathpt(void) { return &dpl_phys236750_native != NULL; }
static void ap_pathpt(int v, int changed) { (void)changed; dpl_phys236750_native = v != 0; }
extern int dpl_matprod_native __attribute__((weak));     /* material (12-12): the matrix product 0x2A60B9 (dpl_matprod_hle.c) */
static int have_matprodn(void) { return &dpl_matprod_native != NULL; }
static void ap_matprodn(int v, int changed) { (void)changed; dpl_matprod_native = v != 0; }
static const char *const k_farfrom_l[] = { "8 / 25 M", "50 / 100 M", "100 / 200 M", "150 / 300 M" };
/* r407: FAR COPS SLEEP (material 11-05, dpl_copsleep_hle.c) dropped: asleep cars lose their lane for good (copsleep_r406_diag.txt).
 * No row; dpl_cops_sleep stays 0 (its initializer), whatever an older options.txt holds. */
extern int dpl_pad_hold;   /* r354 (vita/xk_os_vita_dpl.c): 1 = one pad reading serves 16.7 ms (one pad sample), not 4 ms */
static void ap_padhold(int v, int changed) { (void)changed; dpl_pad_hold = v != 0; }
/* R443 (port, 11-15): PAD RECORD / PAD REPLAY (vita/xk_os_vita_dpl.c): the game's pad readings by frame into
 * ux0:data/DPLVita/pad_rec.txt, and pad_play.txt fed back in their place; a change is taken at this frame boundary
 * (dpl_pad_tools_apply: the replay's file is read there) and the run starts at the next frame. PAD INJECT FILE: the
 * twice-a-second pad_inject.txt look (2.4-5.2 ms each on the game thread in R440); 1 = as before (vita_deploy.py press).
 * R443b (port, 11-16): the look runs on the helper thread dpl_padinj (R442 t1: 44-140 ms a look on the game thread with the
 * card busy); the game thread only reads its flag. */
extern int dpl_pad_rec __attribute__((weak)), dpl_pad_play __attribute__((weak)), dpl_pad_inject __attribute__((weak));
extern void dpl_pad_tools_apply(void) __attribute__((weak));
static int have_padrec(void) { return &dpl_pad_rec != NULL && dpl_pad_tools_apply; }
static int have_padplay(void) { return &dpl_pad_play != NULL && dpl_pad_tools_apply; }
static int have_padinject(void) { return &dpl_pad_inject != NULL; }
/* R443 (port, 11-15): fix pass: a third value, AT NEXT BOOT (dpl_pad_boot_set: pad_boot.txt, which vita/dpl_main.c's boot start reads
 * before the guest's first instruction; the run then starts at the boot's frame 0, at FIXED DT's rate). The row reads it until
 * the reboot (not saved) and its switch is 0 meanwhile (a run in progress ends); leaving it takes the request back. A run the
 * boot started shows ON (dpl_menu_frame, after options.txt). Switch check: the switch is 1 at ON only (map 3). */
extern void dpl_pad_boot_set(int play, int on) __attribute__((weak));
static const char *const k_padrun_l[] = { "OFF", "ON", "AT NEXT BOOT" };
static void ap_padrec(int v, int changed)
{
    dpl_pad_rec = v == 1;
    if (changed) { if (dpl_pad_boot_set) dpl_pad_boot_set(0, v == 2); dpl_pad_tools_apply(); }
}
static void ap_padplay(int v, int changed)
{
    dpl_pad_play = v == 1;
    if (changed) { if (dpl_pad_boot_set) dpl_pad_boot_set(1, v == 2); dpl_pad_tools_apply(); }
}
static void ap_padinject(int v, int changed) { (void)changed; dpl_pad_inject = v != 0; }
/* R444 (port, 11-16; the coordinator's positive control for the replay A/Bs): TEST SPIN (vita/xk_os_vita_dpl.c dpl_test_spin):
 * a 1 ms busy wait on the game thread once a frame, at the first tick after the frame start (decomp's dpl_bd780_hook_pre).
 * Exact (no guest store). SAVED, so the replay legs carry it across boots; while on, the log says so at the first arm and
 * every 5 s ("[testspin] ON ..."). The frame start arms it (dpl_test_spin_frame, below in dpl_menu_frame_start). */
extern int dpl_test_spin __attribute__((weak));
static const char *const k_testspin_l[] = { "OFF", "1 MS" };
static int have_testspin(void) { return &dpl_test_spin != NULL; }
static void ap_testspin(int v, int changed) { (void)changed; dpl_test_spin = v != 0; }
static int have_tring(void) { return &dpl_traffic_ring != NULL; }
static void ap_tring(int v, int changed) { (void)changed; dpl_traffic_ring = v != 0; }
static int have_vjparts(void) { return &dpl_vehjob_parts != NULL; }
static void ap_vjparts(int v, int changed) { (void)changed; dpl_vehjob_parts = v < 1 ? 1 : v > 3 ? 3 : v; }
extern int dpl_anim_lod __attribute__((weak));
static const char *const k_animlod_l[] = { "OFF", "BEYOND 25", "BEYOND 15", "BEYOND 8" };
static int have_animlod(void) { return &dpl_anim_lod != NULL; }
static void ap_animlod(int v, int changed) { (void)changed; dpl_anim_lod = v < 0 ? 0 : v > 3 ? 3 : v; }
/* r333 (material, the user 10-27): the game's own cheap skeletons through its speed governor 0xF4090 */
extern int dpl_skel_lod __attribute__((weak));
static const char *const k_skellod_l[] = { "GAME", "HALF SPEED", "QUARTER SPEED", "ALWAYS" };
static int have_skellod(void) { return &dpl_skel_lod != NULL; }
static void ap_skellod(int v, int changed) { (void)changed; dpl_skel_lod = v < 0 ? 0 : v > 3 ? 3 : v; }
extern int dpl_box99370_memo __attribute__((weak));
static const char *const k_boxmemo_l[] = { "OFF", "ON", "VERIFY" };
static int have_boxmemo(void) { return &dpl_box99370_memo != NULL; }
static void ap_boxmemo(int v, int changed) { (void)changed; dpl_box99370_memo = v < 0 ? 0 : v > 2 ? 2 : v; }
extern int dpl_camlos_every __attribute__((weak));   /* material (11-05): LINE OF SIGHT EVERY N (dpl_lod_camlosm_hle.c); the row's 0, 1, 2, 3 are 0, 2, 3, 4 (LAST) */
static int have_camlosn(void) { return &dpl_camlos_every != NULL; }
static void ap_camlosn(int v, int changed) { (void)changed; dpl_camlos_every = v == 1 ? 2 : v == 2 ? 3 : v == 3 ? 4 : 0; }
static const char *const k_camlosn_l[] = { "OFF", "EVERY 2ND TICK", "EVERY 3RD TICK", "LAST TICK" };
extern int dpl_camlos_typed __attribute__((weak));   /* P2 (10-30): the camera's line-of-sight rows (dpl_lod_camlos_hle.c) */
static int have_camtyped(void) { return &dpl_camlos_typed != NULL; }
static void ap_camtyped(int v, int changed) { (void)changed; dpl_camlos_typed = v != 0; }
extern uint32_t dpl_camlos_timing __attribute__((weak));   /* P2 (10-30): their timers (the copies' too) */
static int have_camtime(void) { return &dpl_camlos_timing != NULL; }
static void ap_camtime(int v, int changed) { (void)changed; dpl_camlos_timing = v != 0; }
extern int dpl_camupd_typed __attribute__((weak));   /* P2 (10-30): the camera update 0x1C7780's row (dpl_lod_camupd_hle.c) */
static int have_camupd(void) { return &dpl_camupd_typed != NULL; }
static void ap_camupd(int v, int changed) { (void)changed; dpl_camupd_typed = v != 0; }
extern uint32_t dpl_camupd_timing __attribute__((weak));   /* P2 (10-30): its timers (the copy's too) */
static int have_camutime(void) { return &dpl_camupd_timing != NULL; }
static void ap_camutime(int v, int changed) { (void)changed; dpl_camupd_timing = v != 0; }
extern int dpl_g22_typed __attribute__((weak));   /* P2 (10-30): the tick's slot-22 call 0x12FB90's row (dpl_lod_g22_hle.c) */
static int have_g22(void) { return &dpl_g22_typed != NULL; }
static void ap_g22(int v, int changed) { (void)changed; dpl_g22_typed = v != 0; }
extern uint32_t dpl_g22_timing __attribute__((weak));   /* P2 (10-30): its timers (the copy's too) */
static int have_g22time(void) { return &dpl_g22_timing != NULL; }
static void ap_g22time(int v, int changed) { (void)changed; dpl_g22_timing = v != 0; }
extern int dpl_e9_typed __attribute__((weak));   /* P2 (10-30): the rows of 0xE9EB0 / 0xD16D0 (dpl_lod_e9_hle.c) */
static int have_e9(void) { return &dpl_e9_typed != NULL; }
static void ap_e9(int v, int changed) { (void)changed; dpl_e9_typed = v != 0; }
extern uint32_t dpl_e9_timing __attribute__((weak));   /* P2 (10-30): their timers (the copies' too) */
static int have_e9time(void) { return &dpl_e9_timing != NULL; }
static void ap_e9time(int v, int changed) { (void)changed; dpl_e9_timing = v != 0; }
extern uint32_t dpl_d2f00_typed __attribute__((weak));   /* P2 (11-18): PERIODIC LIST TYPED, the row of 0xD2F00 (dpl_lod_d2f00_hle.c), default 0 */
static int have_d2f00(void) { return &dpl_d2f00_typed != NULL; }
static void ap_d2f00(int v, int changed) { (void)changed; dpl_d2f00_typed = v != 0; }
extern int dpl_bd210_typed __attribute__((weak));   /* P2 (10-30): the rows of 0xBD210 / 0x1EB2B0 / 0x1EB330 (dpl_lod_bd210_hle.c) */
static int have_bd210(void) { return &dpl_bd210_typed != NULL; }
static void ap_bd210(int v, int changed) { (void)changed; dpl_bd210_typed = v != 0; }
extern uint32_t dpl_bd210_timing __attribute__((weak));   /* P2 (10-30): their timers (the copies' too) */
static int have_bd210time(void) { return &dpl_bd210_timing != NULL; }
static void ap_bd210time(int v, int changed) { (void)changed; dpl_bd210_timing = v != 0; }
extern int dpl_player_typed __attribute__((weak));   /* material (10-29): the player method's rows (dpl_material_player_hle.c) */
static int have_plytyped(void) { return &dpl_player_typed != NULL; }
static void ap_plytyped(int v, int changed) { (void)changed; dpl_player_typed = v != 0; }
extern uint32_t dpl_player_timing __attribute__((weak));   /* material (10-29): their timers (the copies' too) */
static int have_plytime(void) { return &dpl_player_timing != NULL; }
static void ap_plytime(int v, int changed) { (void)changed; dpl_player_timing = v != 0; }
/* R447 (port, 11-17; recchain staged_upd14split via the coordinator's forward_upd14split_r447): CHARACTER UPDATE SPLIT (src/
 * dpl_recchain_sub151probe_hle.c dpl_upd14_split, read by the row 0x14AC60 at each call): ON runs the row's probed copy, its 40 call
 * sites timed into the 5 s split line (the render's split_report, gxm43). EXACT; about 0.8 ms a frame while ON. SAVED, like bd780t. */
extern uint32_t dpl_upd14_split __attribute__((weak));
static int have_upd14split(void) { return &dpl_upd14_split != NULL; }
static void ap_upd14split(int v, int changed) { (void)changed; dpl_upd14_split = v != 0; }
extern int dpl_quadv_typed __attribute__((weak));   /* recchain (10-29): the quad-vertex emitter's row (dpl_rec_quadv_hle.c) */
static int have_qvtyped(void) { return &dpl_quadv_typed != NULL; }
static void ap_qvtyped(int v, int changed) { (void)changed; dpl_quadv_typed = v != 0; }
extern uint32_t dpl_quadv_timing __attribute__((weak));   /* recchain (10-29): its timers (the copy's too) */
static int have_qvtime(void) { return &dpl_quadv_timing != NULL; }
static void ap_qvtime(int v, int changed) { (void)changed; dpl_quadv_timing = v != 0; }
extern int dpl_hudq_typed __attribute__((weak));   /* recchain (10-30): the HUD quad build's row (dpl_rec_hudq_hle.c) */
static int have_hqtyped(void) { return &dpl_hudq_typed != NULL; }
static void ap_hqtyped(int v, int changed) { (void)changed; dpl_hudq_typed = v != 0; }
extern uint32_t dpl_hudq_timing __attribute__((weak));   /* recchain (10-30): its timers (the copy's too) */
static int have_hqtime(void) { return &dpl_hudq_timing != NULL; }
static void ap_hqtime(int v, int changed) { (void)changed; dpl_hudq_timing = v != 0; }
extern int dpl_occinst_typed __attribute__((weak));   /* recchain (10-30): the instance loop's row (dpl_rec_occinst_hle.c) */
static int have_oityped(void) { return &dpl_occinst_typed != NULL; }
static void ap_oityped(int v, int changed) { (void)changed; dpl_occinst_typed = v != 0; }
extern uint32_t dpl_occinst_timing __attribute__((weak));   /* recchain (10-30): its timers (the copy's too) */
static int have_oitime(void) { return &dpl_occinst_timing != NULL; }
static void ap_oitime(int v, int changed) { (void)changed; dpl_occinst_timing = v != 0; }
/* M4 BD780 TIMER (decomp dpl_bd780split_hle.c): the world update 0xBD780 timed by call site */
extern uint32_t dpl_bd780_timing __attribute__((weak));
static int have_bd780t(void) { return &dpl_bd780_timing != NULL; }
static void ap_bd780t(int v, int changed) { (void)changed; dpl_bd780_timing = v != 0; }
/* M4 FX TYPED (decomp dpl_lod_m4fxt_hle.c): the effects step 0x11DAB0 typed; off = the lift's verbatim copy */
extern int dpl_fxt_typed __attribute__((weak));
extern uint32_t dpl_fxt_timing __attribute__((weak));
static int have_fxt(void) { return &dpl_fxt_typed != NULL; }
static void ap_fxt(int v, int changed) { (void)changed; dpl_fxt_typed = v != 0; }
static void ap_fxtt(int v, int changed) { (void)changed; if (&dpl_fxt_timing) dpl_fxt_timing = v != 0; }
static void ap_vehjobdraws(int v, int changed) { (void)changed; dpl_vehjob_draws = v != 0; }
extern int dpl_vehjob_tsplit __attribute__((weak));   /* r340 (physics F1 v4): the join's split in the [veh job] phases line */
static int have_vehjobts(void) { return &dpl_vehjob_tsplit != NULL; }
static void ap_vehjobts(int v, int changed) { (void)changed; dpl_vehjob_tsplit = v != 0; }
extern int dpl_vehjob_fsplit __attribute__((weak));   /* recchain (10-29): F1 2b's flushes in two halves */
static int have_vjfsplit(void) { return &dpl_vehjob_fsplit != NULL; }
static void ap_vjfsplit(int v, int changed) { (void)changed; dpl_vehjob_fsplit = v != 0; }
extern int dpl_vehjob_worker __attribute__((weak));   /* r341 (physics F1 worker A/B): the job on worker 1 (core 1), helpers on 0 / 2 */
static const char *const k_vehjobw_l[] = { "WORKER 0 (CORE 3)", "WORKER 1 (CORE 1)" };
static int have_vehjobw(void) { return &dpl_vehjob_worker != NULL; }
static void ap_vehjobw(int v, int changed) { (void)changed; dpl_vehjob_worker = v != 0; }
extern int dpl_vehjob_walksplit __attribute__((weak));   /* P2 (10-29): F1's walks over the job and its helpers (needs dpl_par_typed_rehold) */
static int have_vjwalks(void) { return &dpl_vehjob_walksplit != NULL; }
static void ap_vjwalks(int v, int changed) { (void)changed; dpl_vehjob_walksplit = v != 0; }
extern int dpl_vehjob_balance __attribute__((weak));   /* P2 (10-30): F1's parts by each worker's measured speed (dpl_vehloop_par_hle.c) */
static int have_vjbal(void) { return &dpl_vehjob_balance != NULL; }
static void ap_vjbal(int v, int changed) { (void)changed; dpl_vehjob_balance = v != 0; }
extern int dpl_vehjob_c1share __attribute__((weak));   /* P2 (11-26): VEHICLE JOB CORE-1 SHARE (dpl_vehloop_par_hle.c), default 100 */
static int have_vjc1(void) { return &dpl_vehjob_c1share != NULL; }
static void ap_vjc1(int v, int changed) { (void)changed; dpl_vehjob_c1share = v < 25 ? 25 : v > 150 ? 150 : v; }
extern int dpl_vehjob_jsteal __attribute__((weak)), dpl_vehjob_hsteal __attribute__((weak));   /* P2 (11-26): VEHICLE JOB STEAL (dpl_vehloop_par_hle.c), default 0 */
static int have_vjsteal(void) { return &dpl_vehjob_jsteal != NULL; }
static int have_vjhsteal(void) { return &dpl_vehjob_hsteal != NULL; }
static void ap_vjsteal(int v, int changed) { (void)changed; dpl_vehjob_jsteal = v != 0; }
static void ap_vjhsteal(int v, int changed) { (void)changed; dpl_vehjob_hsteal = v != 0; }
extern int dpl_vehjob_gsites __attribute__((weak));   /* P2 (11-28): A3 VEHICLE JOB GUARD SITES (dpl_vehloop_par_hle.c), default 0 */
static int have_vjgs(void) { return &dpl_vehjob_gsites != NULL; }
static void ap_vjgs(int v, int changed) { (void)changed; dpl_vehjob_gsites = v != 0; }
extern int dpl_t21_lhits __attribute__((weak));   /* P2 (11-30): T2.1 LAYOUT HITS (dpl_vehloop_par_hle.c), default 0 */
static int have_t21lh(void) { return &dpl_t21_lhits != NULL; }
static void ap_t21lh(int v, int changed) { (void)changed; dpl_t21_lhits = v != 0; }
extern int dpl_vehjob_lcsplit __attribute__((weak));   /* PH-23 (12-15, ADD96 BA54): LIGHT CACHE SPLIT (dpl_vehloop_par_hle.c), default 0 */
static int have_lcsplit(void) { return &dpl_vehjob_lcsplit != NULL; }
static void ap_lcsplit(int v, int changed) { (void)changed; dpl_vehjob_lcsplit = v != 0; }   /* (read at each job light row and each core-0 light move) */
extern int dpl_vehjob_lcpriv __attribute__((weak));   /* PH-27 (12-16, ADD96 BA98 / BA112): LIGHT CACHE PRIVATE (dpl_vehloop_par_hle.c), default 0 */
static int have_lcpriv(void) { return &dpl_vehjob_lcpriv != NULL; }
static void ap_lcpriv(int v, int changed) { (void)changed; dpl_vehjob_lcpriv = v != 0; }   /* (read at each vehicle job fork and each job light row) */
extern int dpl_nearjob;                                /* M4 (12-24, ADD96 BA416 / BA423): NEAR CARS IN THE CAR JOB (dpl/nearjob/dpl_nearjob_hle.c), default 0 */
static const char *const k_nearjob_l[] = { "OFF", "ON", "CHECK (TEST)" };
static void ap_nearjob(int v, int changed) { (void)changed; dpl_nearjob = v; }   /* (read at each vehicle job fork and in the slot's place) */
extern int dpl_vehjob_serorder __attribute__((weak));   /* P2 (10-30): F1's records keep the serial run's draw order on equal keys */
static int have_vjser(void) { return &dpl_vehjob_serorder != NULL; }
static void ap_vjser(int v, int changed) { (void)changed; dpl_vehjob_serorder = v != 0; }
extern int dpl_vehjob_placeahead __attribute__((weak));   /* P2 (10-30): F1's join byte copy on the parts */
static int have_vjpa(void) { return &dpl_vehjob_placeahead != NULL; }
static int g_vjpa_row;
static void ap_vjpa(int v, int changed) { (void)changed; g_vjpa_row = v != 0; dpl_vehjob_placeahead = v != 0; }
extern int dpl_vehjob_placeworker __attribute__((weak));   /* P2 (11-11, A8): more of PLACE AHEAD's placement on the parts (exact) */
static int have_vjpw(void) { return &dpl_vehjob_placeworker != NULL; }
static void ap_vjpw(int v, int changed) { (void)changed; dpl_vehjob_placeworker = v != 0; }
extern int dpl_vehjob_span __attribute__((weak));   /* P2 (12-11): the records built in PLACE AHEAD's span (other addresses, the same records) */
static int have_vjspan(void) { return &dpl_vehjob_span != NULL; }
static void ap_vjspan(int v, int changed) { (void)changed; dpl_vehjob_span = v != 0; }
extern int dpl_vehjob_hand __attribute__((weak));   /* recchain (12-23, RC-29): the vehicle job's records and the box corners by hand (dpl_radd_hand_hle.c, dpl_cull_hle.c) */
static int have_vjhand(void) { return &dpl_vehjob_hand != NULL; }
static void ap_vjhand(int v, int changed) { (void)changed; dpl_vehjob_hand = v != 0; }
extern int dpl_carhand __attribute__((weak));   /* material (12-24, MA-42): the cars' handling 0x22B850 in the short form (dpl_material_carhand_hle.c) */
static int have_carhand(void) { return &dpl_carhand != NULL; }
static void ap_carhand(int v, int changed) { (void)changed; dpl_carhand = v != 0; }
extern int dpl_vehjob_late __attribute__((weak));   /* P2 (11-05): F1's join just before the next frame's sort (results/f1_latejoin_1105.txt) */
static const char *const k_vjlate_l[] = { "OFF", "ON", "ON, NO PLACE AHEAD", "A/B: ON, THEN VEHICLES OWN CORE OFF, BY [render] TABLE" };   /* (the job's length stops mattering, the join's work does: R403, join -58 %, job +20 %) */
static int g_vjlate_row;
static int have_vjlate(void) { return &dpl_vehjob_late != NULL; }
static void ap_vjlate(int v, int changed) { (void)changed; g_vjlate_row = v; }
extern int dpl_vehjob_late_fs __attribute__((weak));   /* P2 (11-07): the late join at the frame start, while core 0 waits for the draw core (results/f1_latejoin_fs_screen_1107.txt) */
static int g_vjfs_row = 1;   /* P2 (11-10): = the row's default; a row at its default is not applied at boot */
static int have_vjfs(void) { return &dpl_vehjob_late_fs != NULL; }
static void ap_vjfs(int v, int changed) { (void)changed; g_vjfs_row = v; }
extern int dpl_vehjob_shop __attribute__((weak));   /* M4 BA299 (12-18): VEHICLE JOB IN SHOPS + GARAGE (src/dpl_tickguard_hle.c); does anything only with LATE JOIN on */
static int have_vjshop(void) { return &dpl_vehjob_shop != NULL; }
static void ap_vjshop(int v, int changed) { (void)changed; dpl_vehjob_shop = v != 0; }
extern int dpl_aux_mark __attribute__((weak));   /* r308 (dpl_offload.c): the region's HLE calls set a mark (1) or not (0); R449: its own line xv_mark_slot[XV_MARK_REGION], read only by crash.txt (no longer the shared xv_cur_fn) */
static int have_auxmark(void) { return &dpl_aux_mark != NULL; }
static void ap_auxmark(int v, int changed) { (void)changed; dpl_aux_mark = v != 0; }
extern int dpl_params_views __attribute__((weak));   /* r307 (material cut 1 views): acts only with PARAMS FUSED */
static int have_paramsviews(void) { return &dpl_params_views != NULL; }
static void ap_paramsviews(int v, int changed) { (void)changed; dpl_params_views = v != 0; }
extern int dpl_params_fused __attribute__((weak));   /* r305 (material cut 1a): the parameter draws call their known rows directly */
static int have_paramsfused(void) { return &dpl_params_fused != NULL; }
static void ap_paramsfused(int v, int changed) { (void)changed; dpl_params_fused = v != 0; }
extern int dpl_setup_fast __attribute__((weak));     /* material (12-14, MA-21): dpl_setup_fast_hle.c; the code in dpl_drawcall_hle.c and dpl_rstate_hle.c */
static const char *const k_setupfast_l[] = { "OFF", "ON", "VERIFY" };
static int have_setupfast(void) { return &dpl_setup_fast != NULL; }
static void ap_setupfast(int v, int changed) { (void)changed; dpl_setup_fast = v; }
/* SERIES DOOR (port, 12-14): the GPU backend's gxm75 (dpl/gxm/series.inc's int dpl_series_door, xd3d_draw_member in xd3d_dpl.inc) with Material's call sites (MA-23: dpl_draw_primitive_ask,
 * dpl_drawcall_hle.c): a repeated draw of a run goes straight into the open series record. Offered only when all three are linked: one missing would be a switch that does nothing */
extern int dpl_series_door __attribute__((weak));
extern int xd3d_draw_member(uint32_t prim, uint32_t data, uint32_t count) __attribute__((weak));
extern void dpl_draw_primitive_ask(xctx *c) __attribute__((weak));
static const char *const k_drdoor_l[] = { "OFF", "VERIFY", "ON" };
static int have_drdoor(void) { return &dpl_series_door != NULL && xd3d_draw_member != NULL && dpl_draw_primitive_ask != NULL; }
static void ap_drdoor(int v, int changed) { (void)changed; dpl_series_door = v < 0 ? 0 : v > 2 ? 2 : v; }
/* FLARE TEST (GPU backend, 12-14, gxm78 / GPU-26): dpl/gxm/flare.inc's int dpl_flare_test, read once a test (the game's sun / moon glow
 * visibility test) at its Begin and at each read; NOT EXACT when not OFF: 1 GPU counts the glow's quad, 2 FORCED FULL = the glow as under
 * open sky everywhere (a check). A plain extern: flare.inc is in every eboot. */
extern int dpl_flare_test;
static const char *const k_flaretest_l[] = { "OFF", "GPU", "FORCED FULL" };
static int have_flaretest(void) { return 1; }
static void ap_flaretest(int v, int changed) { (void)changed; dpl_flare_test = v < 0 ? 0 : v > 2 ? 2 : v; }
/* SERIES TEXTURE (GPU backend, 12-15, gxm80 / GPU-19 D): dpl/gxm/series.inc's int dpl_series_tex, read at each draw the region thread records;
 * EXACT: a draw that differs from its DRAW SERIES run only in a stage's texture (another one of the same format and size) joins the run.
 * 1 COUNT changes nothing (the 5 s line counts them). Checked by DRAW SERIES VERIFY. A plain extern: series.inc is in every eboot. */
extern int dpl_series_tex;
static const char *const k_sertex_l[] = { "OFF", "COUNT", "ON", "ON + SIZE" };   /* gxm104 (12-24): ON + SIZE */
static int have_sertex(void) { return 1; }
static void ap_sertex(int v, int changed) { (void)changed; dpl_series_tex = v < 0 ? 0 : v > 3 ? 3 : v; }
/* the draw path asks the door only then (MA-23's README, gxm75's README): else the row is drawn grey */
static int drdoor_idle(void)
{
    return !(&dpl_setup_fast && dpl_setup_fast) || !(&dpl_draw_series && dpl_draw_series >= 2) || (&dpl_draw_merge && dpl_draw_merge) || (&dpl_params_split && dpl_params_split);
}
extern int dpl_member_rows __attribute__((weak));     /* material (12-14, MA-22): dpl_member_rows_hle.c, called by dpl_drawrun_hle.c */
static const char *const k_memrows_l[] = { "OFF", "ON", "VERIFY" };
extern int dpl_member_rows_linked(void) __attribute__((weak));
static int have_memrows(void) { return &dpl_member_rows != NULL && dpl_member_rows_linked && dpl_member_rows_linked(); }
static void ap_memrows(int v, int changed) { (void)changed; dpl_member_rows = v; }
extern int dpl_member_rows_proj __attribute__((weak));   /* material (12-19, MA-37): MEMBER ROWS for routine 266290, the city at night */
static int have_mrproj(void) { return &dpl_member_rows_proj != NULL && have_memrows(); }
static void ap_mrproj(int v, int changed) { (void)changed; dpl_member_rows_proj = v != 0; }
extern int dpl_member_rows_inst __attribute__((weak));   /* material (12-22, MA-39): MEMBER ROWS for routine 266DD0, the lit instances with a colour of their own */
static int have_mrinst(void) { return &dpl_member_rows_inst != NULL && have_memrows(); }
static void ap_mrinst(int v, int changed) { (void)changed; dpl_member_rows_inst = v != 0; }
extern int dpl_matswitch __attribute__((weak));   /* material (12-22, MA-41): dpl_matswitch_hle.c, a draw's new material in one piece; EXACT */
static int have_matswitch(void) { return &dpl_matswitch != NULL; }
static void ap_matswitch(int v, int changed) { (void)changed; dpl_matswitch = v != 0; }
static int have_commitview(void) { return &dpl_commit_view != NULL; }
static void ap_commitview(int v, int changed) { (void)changed; dpl_commit_view = v != 0; }
/* R456 (the Port, 11-22): VSC DIRECT STORE - Material's B (2) (decomp/results/b_store_v2_1122): dpl/decomp/
 * dpl_effect_hle.c dpl_fx_vscstore (int, initializer 1 = this row's default). DplEffectCommit's vertex constant
 * uploads: 1 ON, one call (xita/recomp/kernel/xd3d_dpl.inc xd3d_vsc_store) stores a changed upload directly, exactly
 * as the HLE call would (an upload it cannot make so takes the HLE as before); 0 OFF, as before; 2 VERIFY, every upload
 * as before, each predicted first and the state after it compared ([fail] on a difference; the 5 s line "vsc direct
 * store ..." gives the 1-row / 4-row split). The commit reads the switch at each upload: a change acts at the next
 * upload. No rtrig key: this row is its only setter (sync, as BOX MEMO). SAVED. The A/B ROW entry is ON / OFF (the
 * coordinator 11-22, ANSWERS 2 (2)): a flip acts at the next upload. */
extern int dpl_fx_vscstore __attribute__((weak));
static const char *const k_vscstore_l[] = { "OFF", "ON", "VERIFY" };
static int have_vscstore(void) { return &dpl_fx_vscstore != NULL; }
static void ap_vscstore(int v, int changed) { (void)changed; dpl_fx_vscstore = v < 0 ? 0 : v > 2 ? 2 : v; }
static int have_blockfast(void) { return &dpl_block_fast != NULL; }
static void ap_blockfast(int v, int changed) { (void)changed; dpl_block_fast = v != 0; }
static int have_drwrap(void) { return &dpl_drawrun_wrap != NULL; }
static void ap_drwrap(int v, int changed) { (void)changed; dpl_drawrun_wrap = v != 0; }
static int have_drbegin(void) { return &dpl_drawrun_begin != NULL; }
static void ap_drbegin(int v, int changed) { (void)changed; dpl_drawrun_begin = v != 0; }
static int have_agentspar(void) { return &dpl_agents_par != NULL; }
static void ap_agentspar(int v, int changed) { (void)changed; dpl_agents_par = v != 0; }
static int have_vehpar(void) { return &dpl_veh_par != NULL; }
static void ap_vehpar(int v, int changed) { (void)changed; dpl_veh_par = v != 0 && !vehjob_on(); }
static const char *const k_vehparjobs_l[] = { "OFF", "FLUSH JOBS", "FLUSH + DRAW JOBS" };
static int have_vehparjobs(void) { return &dpl_veh_par_jobs != NULL; }
static void ap_vehparjobs(int v, int changed) { (void)changed; dpl_veh_par_jobs = v < 0 ? 0 : v > 2 ? 2 : v; }
/* r304 (material, INTEGRATION 60): the tick's entity/physics loop 0x22B850 on typed parts (dpl_material_entitypar.c) */
extern int dpl_entity_par __attribute__((weak));
static int have_entitypar(void) { return &dpl_entity_par != NULL; }
static void ap_entitypar(int v, int changed) { (void)changed; dpl_entity_par = v != 0; }
static void entpar_log(const char *line) { xk_os_log("%s", line); }   /* dpl_entpar_log: its lines carry their "\n" */
/* r300: the region thread's float mode (dpl_offload.c rg_float_mode): ON = the game thread's (exact between the modes) */
extern int dpl_region_x86fp __attribute__((weak));
static int have_rgfp(void) { return &dpl_region_x86fp != NULL; }
static void ap_rgfp(int v, int changed) { (void)changed; dpl_region_x86fp = v != 0; }
/* R450 (port, 11-17; N14, the decomp's forward_n14_r450 and spec v2 2936fc7510e0): MATRICES ON RENDER THREAD - decomp
 * dpl_material_n14_hle.c's int dpl_matdefer (initializer 0 = the row's default). ON: DrawConstants (0x26888D) records its 4x4
 * product's operands as a token, xita xd3d_dpl.inc tags the uploaded rows and the render thread computes them (the same bits;
 * dpl_render_vgl.c). Needs SEND CHANGED CONSTANTS ONLY (vscdelta) on and DRAW MERGE off: otherwise the row is held at 0 and
 * drawn grey (matdefer_refuse each frame, the live switches as rtrig may set them, never the rows; xd3d evaluates any token
 * in place then: policy only). UNSAVED: an experiment, every boot starts OFF. */
extern int dpl_matdefer __attribute__((weak));
/* R450 fix (review M1): the GPU half's capability - dpl_render_vgl.c's `int dpl_render_n14 = 1;` (GPU_HALF_SPEC section 0a):
 * its records carry the token entries and its exec_draw evaluates them. Absent or 0: the row is hidden (one boot line, in
 * opts_apply) and xd3d never defers (xd3d_dpl.inc n14_defer_now reads it too): a tagged row in a record with no entry would
 * reach the GPU as a NaN W row. */
extern int dpl_render_n14 __attribute__((weak));
static int matdefer_gpu(void) { return &dpl_render_n14 != NULL && dpl_render_n14 != 0; }
static int have_matdefer(void) { return &dpl_matdefer != NULL && matdefer_gpu(); }
static const char *matdefer_blocked(void)        /* why the row can't be on now, NULL when it can */
{
    if (!matdefer_gpu()) return "this build's renderer has no N14 half (dpl_render_n14)";   /* R450 fix M1 (hidden then too) */
    if (!dpl_render_get(DPL_RS_VSC_DELTA)) return "SEND CHANGED CONSTANTS ONLY (vscdelta) is off";
    if (&dpl_draw_merge && dpl_draw_merge) return "DRAW MERGE is on";
    return NULL;
}
static void ap_matdefer(int v, int changed) { (void)changed; dpl_matdefer = v != 0 && !matdefer_blocked(); }
static int row_grey(const opt_t *o) { return o->apply == ap_matdefer && matdefer_blocked() != NULL; }   /* drawn grey, can't be set */
/* R450 (port, 11-17): N14's device check D3 - the render thread's per-frame digest of the vertex constants it uploads (the GPU
 * session's int dpl_vc_digest in dpl_render_vgl.c, default 0; GPU_HALF_SPEC section 6). The row shows once that symbol is in the
 * build (weak). UNSAVED: a test. Set by this row only: the GPU half reads no rtrig key for it (R450 fix, review L3), so the 5 s
 * switch check's vcdigest entry (row = global) holds. */
extern int dpl_vc_digest __attribute__((weak));
static int have_vcdigest(void) { return &dpl_vc_digest != NULL; }
static void ap_vcdigest(int v, int changed) { (void)changed; dpl_vc_digest = v != 0; }
/* M4 (sort package): the draw list sort 0x24A927 on the draw core, at the region's start (dpl_lod_offload_hle.c; uint32_t,
 * initializer 0 = this row's default; read once a frame at the skip, so a change mid-frame is safe) */
extern uint32_t dpl_offload_sort_region __attribute__((weak));
static int have_sortregion(void) { return &dpl_offload_sort_region != NULL; }
static void ap_sortregion(int v, int changed) { if (changed) g_sortrg_flip = 1; dpl_offload_sort_region = v != 0; }   /* R432: B3 */
/* r299: the call-site caches of the generated code's indirect calls (xita/recomp/xv_icall.h; OFF: every call through xv_call) */
extern int xv_icall_on __attribute__((weak));
static int have_icall(void) { return &xv_icall_on != NULL; }
static void ap_icall(int v, int changed) { (void)changed; xv_icall_on = v != 0; }
/* E4 FAST COPIES (coordinator, 12-16; ADD96 BA166): xita/recomp/xv_x86rt.c's int xv_fm_movs_on (initializer 0 = this row's default). ON: the
 * game's rep movs copies whose count the compiler knows (generated code and typed handlers with local bases) copy in place over the
 * caller's page table (xv_fm_movs.h) instead of calling x_str_movs. Exact. A plain extern: xv_x86rt.c is in every eboot. */
extern int xv_fm_movs_on;
static void ap_fastcopy(int v, int changed) { (void)changed; xv_fm_movs_on = v != 0; }
/* R431 (runtime batch A1): xv_call's owner-path cache also keeps rows, not only guest functions (xv_x86rt.c owner_miss; one
 * pointer a slot into the immutable tables, a stale slot only misses). OFF: rows resolved at every call. A flip clears the cache
 * at the next miss. Initializer 1 = this row's default. */
extern int xv_call_rowcache __attribute__((weak));
static int have_rowcache(void) { return &xv_call_rowcache != NULL; }
static void ap_rowcache(int v, int changed) { (void)changed; xv_call_rowcache = v != 0; }
/* r297 (recchain 20): the batch cull's record adds as native C (dpl_radd_native_hle.c; OFF: the typed flush) */
extern int dpl_radd_native __attribute__((weak));
static int have_raddnative(void) { return &dpl_radd_native != NULL; }
static void ap_raddnative(int v, int changed) { (void)changed; dpl_radd_native = v != 0; }
/* r296 (gxm8): the effect store hook (dpl_render_vgl.c's light-set diagnostic, decomp section 31), off by default */
extern int dpl_fxhook __attribute__((weak));
static int have_fxhook(void) { return &dpl_fxhook != NULL; }
static void ap_fxhook(int v, int changed)
{
    static int applied = -1;
    if (!changed && applied == v) return;
    dpl_fxhook = v != 0;
    applied = v;
}
/* r290: the CapUnlocker VM profiler (dpl_vmprof.c): ON samples every port thread's real pc, OFF writes vmprof.bin */
extern void dpl_vmprof_set(int on) __attribute__((weak));
static int have_vmprof(void) { return dpl_vmprof_set != NULL; }
static void ap_vmprof(int v, int changed) { if (changed) dpl_vmprof_set(v != 0); }
extern int dpl_crash_handler __attribute__((weak));   /* dpl_crash.c (K5d, r374): the kubridge data-abort handler */
extern int dpl_crash_init(void) __attribute__((weak));
extern void dpl_crash_release(void) __attribute__((weak));
static int have_crash(void) { return &dpl_crash_handler != NULL; }
static void ap_crash(int v, int changed) { (void)changed; dpl_crash_handler = v != 0; if (v) { if (dpl_crash_init) dpl_crash_init(); } else if (dpl_crash_release) dpl_crash_release(); }
extern int dpl_pmu __attribute__((weak));            /* dpl_pmu.c (r379): libperf's per-thread PMU counters */
static const char *const k_pmu_l[] = { "OFF", "CORE", "MEMORY", "SYNC" };
static int have_pmu(void) { return &dpl_pmu != NULL; }
static void ap_pmu(int v, int changed) { (void)changed; dpl_pmu = v; }
extern int dpl_hitch_log __attribute__((weak));     /* R443 (port, 11-15): HITCH LOG, dpl_hitch.c (a record a frame; the [hitch] lines) */
static int have_hitch(void) { extern int dpl_hitch_log __attribute__((weak)); return &dpl_hitch_log != NULL; }
static void ap_hitch(int v, int changed) { extern int dpl_hitch_log __attribute__((weak)); (void)changed; if (&dpl_hitch_log) dpl_hitch_log = v != 0; }
extern int xgl_no_lock __attribute__((weak));      /* r276: the no-vitaGL layer (DPL_NO_VITAGL builds only), xgl_core.c */
static int have_xglnolock(void) { return &xgl_no_lock != NULL; }
static void ap_xglnolock(int v, int changed) { (void)changed; xgl_no_lock = v != 0; }
static int have_gxmprof(void) { return &dpl_gxm_prof != NULL; }
static void ap_gxmprof(int v, int changed) { (void)changed; dpl_gxm_prof = v != 0; }
/* R443 (port, 11-15): GXM OWNER CHECK (dpl/dpl_gxmown.c, its wraps in vita/CMakeLists.txt): each GXM call site off the render
 * thread once in the log, a 5 s summary while on; 0 off (default, = the switch's initializer), 1 on, 2 on + SELF TEST (one
 * fake call from the game thread, never into GXM, flagged at the next report: the check's positive control). Only in a
 * -DDPL_GXM_OWNER=ON build (default OFF: no dpl_gxm_own, the row not offered); not saved (opt_unsaved), like gxmprof */
extern int dpl_gxm_own __attribute__((weak));
static int have_gxmown(void) { return &dpl_gxm_own != NULL; }
static void ap_gxmown(int v, int changed) { (void)changed; dpl_gxm_own = v; }
static const char *const k_gxmown_l[] = { "OFF", "ON", "ON + SELF TEST" };
extern int xd3d_rg_guard __attribute__((weak));
static int have_rgguard(void) { return &xd3d_rg_guard != NULL; }
static void ap_rgguard(int v, int changed) { (void)changed; xd3d_rg_guard = v != 0; }
extern int dpl_offload_join_early __attribute__((weak));   /* dpl_offload.c: where the overlap ends */
extern int dpl_offload_join_handoff __attribute__((weak));   /* dpl_offload.c: B3, the hand-off join (0 / 1 / 2 VERIFY) */
static const char *const k_window_l[] = { "FRAME AND TICKS", "FRAME ONLY", "TO THE HAND-OFF", "HAND-OFF VERIFY" };
extern int dpl_offload_menus_inline __attribute__((weak));   /* dpl_offload.c: menu / pause frames' passes on core 0 */
static const char *const k_dpmenus_l[] = { "AS SET ABOVE", "GAME CORE" };
static int have_dpmenus(void) { return have_offload() && &dpl_offload_menus_inline != NULL; }
static void ap_dpmenus(int v, int changed) { (void)changed; dpl_offload_menus_inline = v; }
static int have_window(void) { return have_offload() && &dpl_offload_join_early != NULL; }
static void ap_window(int v, int changed)
{
    (void)changed;
    dpl_offload_join_early = v == 1;
    if (&dpl_offload_join_handoff) dpl_offload_join_handoff = v == 2 ? 1 : v == 3 ? 2 : 0;   /* (B3: not join_early, a bool) */
}
static int have_params_split(void) { return &dpl_params_split != NULL; }
extern uint32_t dpl_offload_arena_copy __attribute__((weak)), dpl_offload_rebase __attribute__((weak));   /* dpl_lod_offload_hle.c */
static int have_offload_dbg(void) { return &dpl_offload_arena_copy != NULL && &dpl_offload_rebase != NULL; }
static void ap_arena_copy(int v, int changed) { (void)changed; dpl_offload_arena_copy = (uint32_t)v; }
extern uint32_t dpl_offload_arena_skip __attribute__((weak));   /* recchain (10-30, K2 step 1): dpl_lod_offload_hle.c */
static int have_arena_skip(void) { return &dpl_offload_arena_skip != NULL; }
static void ap_arena_skip(int v, int changed) { (void)changed; dpl_offload_arena_skip = (uint32_t)v; }
extern uint32_t dpl_offload_hole_skip __attribute__((weak));   /* P2 (11-17) REBASE HOLE SKIP: dpl_lod_offload_hle.c, default 0 */
static int have_holeskip(void) { return &dpl_offload_hole_skip != NULL; }
static void ap_holeskip(int v, int changed) { (void)changed; dpl_offload_hole_skip = (uint32_t)v; }
extern uint32_t dpl_offload_sort_early __attribute__((weak)), dpl_offload_rebase_list __attribute__((weak));   /* M4-14 (12-14): dpl_lod_offload_hle.c, default 0 */
static int have_sortearly(void) { return &dpl_offload_sort_early != NULL; }
static void ap_sortearly(int v, int changed) { (void)changed; dpl_offload_sort_early = v != 0; }
static int have_rblist(void) { return &dpl_offload_rebase_list != NULL; }
static void ap_rblist(int v, int changed) { (void)changed; dpl_offload_rebase_list = v != 0; }
extern uint32_t dpl_offload_copy_early __attribute__((weak));   /* M4-14 part 3 (12-14): dpl_lod_offload_hle.c, default 0 */
static const char *const k_copyearly_l[] = { "OFF", "ON", "VERIFY" };
static int have_copyearly(void) { return &dpl_offload_copy_early != NULL; }
static void ap_copyearly(int v, int changed) { (void)changed; dpl_offload_copy_early = v < 0 ? 0u : v > 2 ? 2u : (uint32_t)v; }
extern uint32_t dpl_offload_up_ranges __attribute__((weak));   /* recchain (10-30, K2 S BYTE RANGES): dpl_lod_offload_hle.c */
static int have_up_ranges(void) { return &dpl_offload_up_ranges != NULL; }
static void ap_up_ranges(int v, int changed) { (void)changed; dpl_offload_up_ranges = (uint32_t)v; }
static void ap_view_rebase(int v, int changed) { (void)changed; dpl_offload_rebase = (uint32_t)v; }
static void ap_params_split(int v, int changed) { (void)changed; dpl_params_split = (uint32_t)v; }
extern uint32_t dpl_offload_staging __attribute__((weak));   /* dpl_offload_hle.c: the region draws UP geometry from prepare's copies */
static int have_staging(void) { return have_offload() && &dpl_offload_staging != NULL; }
static void ap_staging(int v, int changed) { (void)changed; dpl_offload_staging = (uint32_t)v; }
extern uint32_t dpl_offload_snap_all __attribute__((weak));  /* dpl_lod_offload_hle.c: views 4-15 snapshotted too (debugging) */
static int have_snapall(void) { return have_offload() && &dpl_offload_snap_all != NULL; }
static void ap_snapall(int v, int changed) { (void)changed; dpl_offload_snap_all = (uint32_t)v; }
extern int dpl_offload_after_frame __attribute__((weak));     /* dpl_offload.c: the order test (OWN CORE) */
static int have_afterframe(void) { return have_offload() && &dpl_offload_after_frame != NULL; }
static void ap_afterframe(int v, int changed) { (void)changed; dpl_offload_after_frame = v; }
extern int dpl_offload_post_pos __attribute__((weak));       /* dpl_frame_hle.c: where the order test posts the region */
/* r208: also inside slot 3's game update 0x135000 (the coordinator's postpos2: 99 its start, 100 + i after its call i) */
static const char *const k_postpos_l[] = { "AT THE JOIN", "BEFORE THE SLOTS", "AFTER SLOT 0", "AFTER SLOT 1", "AFTER SLOT 2",
                                           "AFTER SLOT 3", "UPDATE START", "AFTER VEHICLES", "AFTER 196EB0", "AFTER LOD",
                                           "AFTER 151DC0", "AFTER 19BBD0", "AFTER 9C0E0", "AFTER PARTICLES", "AFTER WHEEL SMOKE",
                                           "AFTER WORLD OBJECTS", "AFTER 20BBC0", "AFTER ACTOR MESSAGES", "AFTER VCALL B8",
                                           "AFTER VCALL BC", "AFTER 811E0", "AFTER LITTER",
                                           /* r211: inside slot 3's traversal before the update (postpos3, dpl_slot3split_hle.c) */
                                           "S3: BE6A0 ENTRY", "S3: AFTER VCALL 1C", "S3: AFTER VCALL 50",
                                           "S3: AFTER 1C6420", "S3: AFTER 1C6C10", "S3: AFTER VCALL B0", "S3: AFTER VCALL 14",
                                           "S3: 1C9D50 ENTRY", "S3: AFTER EFFECTS", "S3: AFTER SKY B7A10",
                                           "S3: AFTER 1C6420 (2)", "S3: AFTER 1C6430" };
static const int k_postpos_v[] = { -1, 0, 1, 2, 3, 4, 99, 100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114,
                                   200, 201, 211, 212, 213, 214, 215, 220, 221, 222, 223, 224 };
static int have_postpos(void) { return have_afterframe() && &dpl_offload_post_pos != NULL; }
static void ap_postpos(int v, int changed)
{
    (void)changed;
    dpl_offload_post_pos = v >= 0 && v < (int)(sizeof k_postpos_v / sizeof k_postpos_v[0]) ? k_postpos_v[v] : -1;
}
extern uint32_t dpl_remap_lag_test __attribute__((weak));   /* dpl_lod_offload_hle.c: the overlap's remap lag, draw passes OFF */
static int have_remaplag(void) { return &dpl_remap_lag_test != NULL; }
static void ap_remaplag(int v, int changed) { (void)changed; dpl_remap_lag_test = (uint32_t)v; }
extern uint32_t dpl_offload_up_incr __attribute__((weak));  /* dpl_lod_offload_hle.c: staging copies of changed pages only */
static int have_upincr(void) { return have_offload() && &dpl_offload_up_incr != NULL; }
static void ap_upincr(int v, int changed) { (void)changed; dpl_offload_up_incr = (uint32_t)v; }
/* E2 (R428; VitaKotor2's switch mode 'a'): A/B ROW flips one live row between two values every A/B PERIOD seconds of
 * play, so both legs of an A/B come from one drive and the scene's drift cancels; each flip is a menu change (ab_frame,
 * below g_opts), so its "[menu] key = N (was M)" line marks the leg for the verdict script's 5 s blocks. Candidates: rows
 * whose apply takes effect at once (read again each frame or draw); none of k_boot_apply's, the next-start or the
 * unsaved rows. Leg A: the row's value when picked; leg B: alt, or base when the row already is at alt. Both unsaved. */
int dpl_menu_ab_row = 0;                         /* A/B ROW: 0 off, else 1 + the row's index in k_ab */
int dpl_menu_ab_per = 2;                         /* A/B PERIOD: an index into k_abper_s (35 s) */
static const struct { const char *key; int16_t alt, base; } k_ab[] = {
    { "drawmerge", 1, 0 },    /* ON; gxm/merge.inc mg_mode_check: a change commits the held record at the next draw */
    { "sortregion", 0, 1 },   /* OFF (default ON since the LAYOUT build, PO-5e 11-30); read once a frame at the sort's skip */
    { "freuse", 0, 1 },       /* OFF (default ON since 11-16); gxm26 xgl_draw.c, read each draw (OFF drops the kept buffer: ON starts from a new one) */
    { "icall", 0, 1 },        /* OFF; xv_icall.h: the sites keep their entries, and xv_call_ic counts no misses while off */
    { "nearfull", 0, 1 },     /* ON; tick60 rev h (c): read at each wheel visit (dpl_tick60_near_traffic) */
    { "walkgate", 0, 1 },     /* ON; tick60 rev h (e): read at each walk (dpl_tick60_walk_gate) */
    { "rbfast", 0, 1 },       /* REFERENCE (default FAST since 11-12); B1: dpl_rebase_fast read at each rebase scan (region thread) */
    { "oncecull", 0, 1 },     /* OFF (default ON since 11-12); M6 LITTER VIEW CULL: read per litter pair (the flushes) */
    { "vjpw", 0, 1 },         /* OFF (default ON); A8 PLACE ON WORKER: taken at the next fork */
    { "paramsviews", 0, 1 },  /* OFF (default ON since 11-12); dpl_params_pv reads it on every parameter draw (Material, 11-11) */
    { "piecefirst", 0, 1 },   /* OFF (default ON since 11-12); PIECES TEST FIRST: dpl_piece_first read at each 0x19E500 (the gate; Material 11-11) */
    { "rowcache", 0, 1 },     /* OFF (default ON); A1: owner_miss sees the flip at the next miss and clears every slot */
    { "skipundrawn", 0, 2 },  /* OFF (default ANY, gxm30); gxm28: dpl_skip_undrawn read at each draw (the speed composite's mask is real) */
    { "boxreject", 0, 1 },    /* OFF (default ON since 11-13); P2 BOX REJECT: dpl_boxreject read at each sub-box test (0x18450, the world step) */
    { "walknear", 0, 1 },     /* OFF (default ON); tick60 rev k: read at each walk (dpl_tick60_walk_near) */
    { "glowreal", 2, 0 },     /* ALL (default OFF); gxm31: dpl_glow_real read at each offscreen draw (a change switches at the next one) */
    { "boxskip", 0, 1 },      /* OFF (default ON since 11-16); P2 REJECT SKIPS THE CALL: dpl_boxrej_skipcall read at each separated sub-box pair (needs BOX REJECT on) */
    { "sweeptyped", 0, 1 },   /* OFF (default ON); P2 WHEEL RAYS TYPED: dpl_sweep_typed read at each 0x18AF0 call */
    { "partcull", 0, 1 },     /* ON; M6 PER-PART CAR CULL: dpl_m6_part_cull read per car part (0x252250's once branches) */
    { "holeskip", 0, 1 },     /* ON; P2 REBASE HOLE SKIP: dpl_offload_hole_skip read at each prepare (the region's rebase uses that prepare's list) */
    { "night4000", 0, 1 },    /* JOB ONLY (default OFF from R458, E7 11-26); P2 NIGHT RECORDS NATIVE: dpl_radd_night4000 read at each record's component mask (0x25D8E0; acts at night only: [0x3E0048] = 1) */
    { "boundsdrop", 0, 1 },   /* OFF (default ON = DROP); gxm51 BOUNDS DROP: dpl_bounds_drop latched once a draw at the top of exec_draw (bd_draw_begin, rev 2); legs DROP / OFF, the net (coordinator 11-22 Q1) */
    { "vscstore", 0, 1 },     /* OFF (default ON); R456 VSC DIRECT STORE: dpl_fx_vscstore read at each effect upload */
    { "fastshadow", 0, 1 },   /* ON (default OFF); R457 FAST SHADOWS: dpl_fast_shadows read at each shadowed pass (FULL only) */
    { "reclidx", 0, 1 },      /* OFF (default ON since R453); gxm45 LATE INDICES: dpl_rec_lidx read at each indexed draw */
    { "partk", 1, 0 },    /* ON; recchain B4 K1-K3 (11-26): dpl_radd_partk read at each part-mode job (the vehicle job's flush / draw records, cores 1 and 3) */
    { "vjc1", 100, 25 },      /* 100 (default 25 since R469, BA155); P2 VEHICLE JOB CORE-1 SHARE: read where 2b's ranges are cut (vj_targets, on the job's worker) */
    { "vjsteal", 1, 0 },      /* ON (default OFF); P2 JOIN STEAL: read at each join (dpl_vehjob_join) */
    { "vjhsteal", 1, 0 },     /* ON (default OFF); P2 HELPER STEAL: read when a part ends its range */
    { "vehjob", 0, 1 },       /* OFF (default ON); P2 VEHICLES OWN CORE (NOT EXACT): dpl_veh_job read at the next fork (as step 14 of Sitting 6 flipped it live); refused to start under FIXED DT (k_fixdt_refused, ab_fixdt_refused) */
    { "vsremap", 0, 1 },      /* ON (default OFF); gxm58 B2 VERTEX CONSTANTS PACKED: dpl_vs_remap read at each program lookup */
    { "dqpin", 0, 2 },        /* CORE 3 (default OFF); PO-5c gxm56 rev 2 DISPLAY QUEUE CORE: xgl_dq_pin read at each display callback (the next flip) */
    { "cop60eval", 0, 1 },    /* ON; recchain cop60 package 2 (11-22): dpl_tick60_copeval read at each police tick (0x72F2D's reload, 0x7305B's second 0x777E0 call; acts at 60 Hz only) */
    { "inwalk", 0, 1 },    /* OFF (default ON since 12-14); recchain input walk (12-11): dpl_inwalk, read at each walk */
    { "vjspan", 0, 1 },    /* OFF (default ON since 12-14); P2 VEHICLE JOB SPAN BUILD (12-11): dpl_vehjob_span read at each fork */
    { "drseries", 0, 3 },     /* OFF (default ON since 12-14); gxm69 DRAW SERIES: dpl_draw_series read at each draw on the draw core's region thread */
    { "water", 0, 1 },    /* OFF (default ON since 12-14); material water (12-12): dpl_water_native, read once a frame with water */
    { "meshnat", 0, 1 },    /* OFF (default ON since 12-14); material mesh (12-12): dpl_mesh_native, read at each copy */
    { "sincos", 0, 1 },    /* OFF (default ON since 12-14); material sincos (12-12): dpl_sincos_native, read at each call */
    { "emitnat", 0, 1 },    /* ON; material emitters (12-12): dpl_emit_native, read at each emitter */
    { "groundnat", 0, 1 },    /* ON; material ground query (12-12): dpl_ground_native, read at each query */
    { "matprodn", 0, 1 },    /* OFF (default ON since 12-14); material matrix product (12-12): dpl_matprod_native, read at each product */
    { "sndidle", 0, 1 },    /* OFF (default ON since 12-14); recchain (12-12): dpl_snd_idle, read at each call */
    { "partnat", 0, 1 },    /* OFF (default ON since 12-14); recchain (12-12): dpl_part_native, read at each call */
    { "fx60", 0, 1 },    /* ON; recchain effects rate (12-12): dpl_tick60_fx, read at each tick; acts at 60 Hz only */
    { "sortearly", 0, 1 },    /* OFF (default ON since 12-15); M4-14 (12-14): dpl_offload_sort_early, read at each hand-off */
    { "rblist", 0, 1 },       /* OFF (default ON since 12-15); M4-14 (12-14): dpl_offload_rebase_list, read at each prepare */
    { "copyearly", 0, 1 },    /* OFF (default ON since 12-15); M4-14 part 3 (12-14): dpl_offload_copy_early, read at each frame start */
    { "setupfast", 0, 1 },   /* OFF (default ON since 12-15); material (12-14, MA-21): dpl_setup_fast, read at each draw; nothing is kept from draw to draw */
    { "memrows", 0, 1 },   /* OFF (default ON since 12-15); material (12-14, MA-22): dpl_member_rows, read once a run */
    { "pairsnat", 0, 1 },    /* ON; m6 pair walk (12-14): dpl_pairs_native, read at each call */
    { "road", 0, 1 },    /* ON; recchain (12-14): dpl_road_native, read at each call */
    { "drdoor", 0, 2 },   /* OFF (default ON since 12-15); port (12-14), gxm75 + MA-23: dpl_series_door, read at each run of the draw run loop */
    { "carsearch", 0, 1 },   /* ON; m6 car search (12-14): dpl_search_native, read at each call */
    { "contsnd", 0, 1 },     /* ON; m6 contact sound (12-14): dpl_csound_native, read at each call */
    { "lcsplit", 0, 1 },     /* ON; PH-23 LIGHT CACHE SPLIT (12-15): dpl_vehjob_lcsplit, read at each job light row and each core-0 light move */
    { "keysnat", 0, 1 },    /* OFF (default ON since R473); m6 key search (12-16): dpl_keysearch_native, read at each call */
    { "animnat", 0, 1 },    /* OFF (default ON since R473); recchain bone keys (12-17): dpl_animnat_native, read at each call */
    { "wssplit", 0, 1 },    /* ON; physics ground pass split (12-18): dpl_ws_split, read at each substep */
    { "dsfast", 0, 1 },    /* OFF (default ON since R473); sound calls fast path (12-18, Port): dpl_ds_fast, read at each sound call */
    { "sort2a", 0, 1 },    /* OFF (default ON, BA318); recchain night sort (12-19): dpl_sort_native_2a, read at each sort */
    { "mrproj", 0, 1 },    /* OFF (default ON, BA318); material (12-19, MA-37): dpl_member_rows_proj, read once a run */
    { "sndnat", 0, 1 },    /* OFF (default ON since R473); recchain sound pass (12-20): dpl_sndnat_native, read at each pass */
    { "posenat", 0, 1 },    /* OFF (default ON since R473); recchain pose maths (12-20): dpl_pose_native, read at each call */
    { "sprnat", 0, 1 },    /* OFF (default ON since R474); recchain sprites (12-21): dpl_sprnat_native, read at each call */
    { "psfast", 0, 1 },    /* ON (default OFF); GPU backend gxm92 (12-21): dpl_ps_fastprec, read at each program lookup */
    { "viewrec", 0, 1 },   /* OFF (default ON since R474); M6 draw records (12-21, BA332): dpl_viewrec_nat, read at each call */
    { "hudev", 0, 1 },   /* OFF (default ON since R475); M6 HUD events (12-22, BA336 5): dpl_hudev_nat, read at each call */
    { "cullall", 0, 1 },    /* OFF (default ON since R475); recchain cull (12-22): dpl_cullnat_native, read at each call */
    { "raynat", 0, 1 },    /* OFF (default ON since R475); material ray walk (12-22): dpl_ray_native, read at each ray */
    { "pathnat", 0, 1 },    /* OFF (default ON since R477); recchain path search (12-22): dpl_pathnat_native, read at each call */
    { "ringclr", 0, 1 },    /* OFF (default ON since R477); recchain ring clear (12-22): dpl_ringclr_native, read at each call */
    { "solvnat", 0, 1 },    /* OFF (default ON since R477); Physics solver (12-22): dpl_solver_native, read at each call */
    { "roadrefl", 1, 0 },    /* WET ROAD (default OFF); GPU backend gxm93 (12-22): dpl_road_refl, read at each draw */
    { "boxnat", 0, 1 },    /* OFF (default ON since R478); Physics pairs (12-22): dpl_boxes_native, read at each call */
    { "motnat", 0, 1 },    /* OFF (default ON since R478); Physics motion (12-22): dpl_motion_native, read at each call */
    { "mrinst", 0, 1 },    /* OFF (default ON since R478); material (12-22, MA-39): dpl_member_rows_inst, read at each run and draw */
    { "occnat", 0, 1 },   /* OFF (default ON since R479); M6 occlusion shapes (12-22, BA371): dpl_occ_nat, read at each call */
    { "matswitch", 0, 1 },    /* OFF (default ON since R479); material (12-22, MA-41): dpl_matswitch, read at each call */
    { "fogkey", 0, 1 },    /* OFF (default ON); GPU backend gxm96 (12-23): dpl_fog_key, read at each draw */
    { "rain", 1, 0 },    /* ON (default OFF); GPU backend gxm97 (12-23): dpl_rain, read at each present */
    { "wetold", 1, 0 },    /* AS R479 (default NEW); GPU backend gxm97 (12-23): dpl_wet_old, read at each wet draw */
    { "fxglow", 0, 1 },    /* OFF (default ON); recchain light glows (12-23): dpl_fxglow_native, read at each call */
    { "vjhand", 0, 1 },    /* OFF (default ON); recchain RC-29 (12-23): dpl_vehjob_hand, read once a job */
    { "wheelfx", 0, 1 },    /* OFF (default ON); GPU backend gxm100 (12-23): dpl_wheel_fx, read at each present */
    { "carhand", 0, 1 },    /* OFF (default ON); material MA-42 (12-24): dpl_carhand, read once a tick */
    { "roadshine", 0, 1 },    /* STRONG (default GAME); GPU backend gxm107 (12-24): dpl_road_shine, read at each frame boundary */
    { "ownglow", 1, 0 },    /* ON (default OFF); GPU backend gxm108 (12-24): dpl_own_glow, read at each frame's chain */
    { "ownblur", 0, 1 },    /* OFF (default ON since gxm109); GPU backend gxm108 (12-24): dpl_own_blur, read at each frame's chain */
    { "hdmodels", 1, 0 },    /* TK + HIS CAR (default OFF); port (12-26): dpl_hdmodels, read at each draw */
    { "carenv", 1, 0 },    /* REAL (default GAME); port (12-26): dpl_car_env, read at each draw */
    { "movielight", 1, 0 },    /* ON (default OFF); port (12-26): dpl_movie_light, read at each present */
    { "saturation", 3, 2 },    /* HIGH (default GAME); port (12-26): dpl_saturation, read at each present */
    { "nightlight", 1, 2 },    /* DARKER (default GAME); port (12-26): dpl_night_light, read at each present */
    { "hdpaint", 1, 0 },    /* FIRST (default NEW); port (12-27): dpl_hdpaint, read at each draw of the HD car */
};
static const char *const k_abrow_l[] = { "OFF", "DRAW MERGE", "SORT ON DRAW CORE", "FRAGMENT REUSE", "CALL CACHE", "NEAR TRAFFIC FULL",
                                         "WALK FULL RATE", "REBASE FAST", "LITTER VIEW CULL", "PLACE ON WORKER", "PARAMS VIEWS",
                                         "PIECES TEST FIRST", "CALL ROW CACHE", "UNDRAWN TARGETS", "BOX REJECT", "WALK NEAR",
                                         "SPEED BLUR + GLOW", "BOX SKIP CALLS", "WHEEL RAYS TYPED", "PER-PART CAR CULL", "REBASE HOLE SKIP", "NIGHT RECORDS NATIVE", "BOUNDS DROP",
                                         "VSC DIRECT STORE", "FAST SHADOWS", "LATE INDICES", "PART CHECKS FAST", "VEHICLE JOB CORE-1 SHARE", "VEHICLE JOB JOIN STEAL", "VEHICLE JOB HELPER STEAL", "VEHICLES OWN CORE", "VERTEX CONSTANTS PACKED", "DISPLAY QUEUE CORE 3", "COP CHECKS AT FULL RATE", "INPUT WALK NATIVE", "VEHICLE JOB SPAN BUILD", "DRAW SERIES", "WATER NATIVE", "MESH COPY NATIVE", "SINE COSINE NATIVE", "EMITTER STEP NATIVE", "GROUND QUERY NATIVE", "MATRIX PRODUCT NATIVE", "SOUND SKIP IDLE VOICES", "PARTICLE BUILD NATIVE", "EFFECTS AT FULL RATE", "SORT EARLY", "REBASE BY LIST", "EARLY COPY", "SETUP FAST", "MEMBER ROWS", "PAIR WALK NATIVE", "ROAD STEP NATIVE", "SERIES DOOR", "CAR SEARCH NATIVE", "CONTACT SOUND NATIVE", "LIGHT CACHE SPLIT", "KEY SEARCH NATIVE", "BONE KEYS NATIVE", "GROUND PASS SPLIT", "SOUND CALLS FAST PATH", "SORT NATIVE NIGHT", "NIGHT MEMBER ROWS", "SOUND PASS NATIVE", "POSE MATHS NATIVE", "SPRITES NATIVE", "PIXEL SHADERS FAST", "DRAW RECORDS NATIVE", "HUD EVENTS NATIVE", "CULL ALL NATIVE", "RAY WALK NATIVE", "PATH SEARCH NATIVE", "RING CLEAR NATIVE", "PROP SOLVER NATIVE", "ROAD REFLECTIONS", "PROP PAIRS NATIVE", "PROP MOTION NATIVE", "INSTANCE MEMBER ROWS", "OCCLUSION SHAPES NATIVE", "MATERIAL SWITCH NATIVE", "FOG KEYED SHADERS", "RAIN", "WET ROAD SHADER AS R479", "LIGHT GLOWS NATIVE", "VEHICLE JOB BY HAND", "WHEEL SPRAY + TRACKS", "CARS HANDLING SHORT FORM", "ROAD SHINE", "GLOW", "SPEED BLUR", "HD MODELS", "CAR REFLECTIONS", "MOVIE LIGHT", "SATURATION", "NIGHT LIGHT", "HD CAR PAINTWORK" };   /* R428 review: no GLOW
                                           PASSES (its leg B leaked into options.txt) and no DECAL UNITS (X4 brought the flicker back);
                                           SPEED BLUR + GLOW (gxm31, glowreal) is another row: the glow chain drawn, not the passes */
_Static_assert(sizeof k_abrow_l / sizeof k_abrow_l[0] == 1 + sizeof k_ab / sizeof k_ab[0], "A/B ROW: OFF + one label a k_ab row");
static const int k_abper_s[] = { 15, 25, 35, 55 };   /* multiples of the 5 s log block; none a likely lap divisor (M5) */
static const char *const k_abper_l[] = { "15 S", "25 S", "35 S", "55 S" };
static void ap_abrow(int v, int changed) { (void)changed; dpl_menu_ab_row = v; }
static void ap_abper(int v, int changed) { (void)changed; dpl_menu_ab_per = v; }

/* ideas_1129 RESTART NOW (Port, rev 2 11-30): an action row, the PORT page's (appended at the table close), offered only while a
 * row that acts at the next start differs from this boot's value (restart_rows, below the table). AT MENU CLOSE: its apply
 * only takes the request (rev 2, skeptic F4: never a restart inside opts_apply's walk); restart_poll, right after
 * opts_apply in dpl_menu_frame, restarts once PAD RECORD's file is closed and the game has no file open for writing - the
 * game goes on meanwhile, for 2 s at most (the coordinator's Q18), then a refusal line on screen and a [fail] line. The
 * restart: options.txt saved (the close's SAFE SAVE; once more if that one failed, else refused), the log synced, the eboot
 * started again (sceAppMgrLoadExec, as SPECIAL CONFIGURATIONS does in vita/dpl_settings.c). The crash handler stays
 * registered (rev 2, F3: as at the user's own quit; 329 boots logged "previous handler 0x0"). Not saved (opt_unsaved), no
 * global, no switch: every boot starts at "-". EXACT: nothing of the game changes before the restart. Per frame: the row's
 * avail() in opts_apply's walk (a static) and one load of g_restart_req (Q20: ~20-50 ns accepted). */
static const char *const k_restart_l[] = { "-", "AT MENU CLOSE" };
static int g_restart_avail;                          /* restart_avail_update (build): a next-start row differs now */
static int g_restart_req;                            /* rev 2 (F4): ap_restart's request, taken by restart_poll after opts_apply */
static uint64_t g_restart_t0;                        /* the request's time: restart_poll's 2 s bound (Q18) */
static int g_close_saved;                            /* rev 2 (F10): the last menu close's options_save result */
static int have_restart(void) { return g_restart_avail; }
static void ap_restart(int v, int changed)
{
    if (!changed || v != 1) return;
    g_restart_req = 1;
    g_restart_t0 = sceKernelGetProcessTimeWide();
    opt_reset("restart");                            /* the row back at "-"; the request waits for restart_poll */
}

static opt_t g_opts[] = {
    { "traffic", "TRAFFIC DENSITY", "CIVILIAN CARS SPAWNED (MISSION TRAFFIC KEEPS ITS OWN RULES, SCALED)",
      PG_PERF, K_CHOICE, 0, 4, 1, 2, k_pct, ap_traffic, have_density, 0, 0, 1 },   /* r332: sync - the 25% default applied from boot (r319-r331 ran 100% until changed) */
    { "peds", "PEDESTRIAN DENSITY", "PEDESTRIANS SPAWNED; ONES ALREADY OUT LEAVE AS YOU DRIVE AWAY",
      PG_PERF, K_CHOICE, 0, 4, 1, 2, k_pct, ap_peds, have_density, 0, 0, 1 },   /* r332: sync - the 25% default applied from boot (r319-r331 ran 100% until changed) */
    { "pedfill", "SKIP PED REFILL AT 0 %", "ON: WITH PEDESTRIAN DENSITY OFF THE GAME STOPS RE-TRYING A PEDESTRIAN REFILL IT CANNOT DO (NOT EXACT AT 0 %; OFF: AS THE GAME)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_pedfill, have_pedfill, 0, 0 },   /* P2 (10-30): the 0 % density trap (default on) */
    { "music", "MUSIC", "PROTOTYPE: ITS RECORDINGS IN RETAIL'S SLOTS. RETAIL + PROTO: RETAIL'S PLUS THE PROTOTYPE'S CUT SONGS (FROM THE NEXT TRACK)",
      PG_SPEC, K_CHOICE, 0, 2, 1, 0, k_music3_l, ap_music, have_music, 0, 0 },   /* r320; r331 RETAIL + PROTO */
    { "videos", "VIDEOS", "PROTOTYPE: THE PROTOTYPE'S CUTSCENES FROM UX0:DATA/DPLVITA/PROTO (FROM THE NEXT MOVIE; CREDITS STAY RETAIL'S)",
      PG_SPEC, K_CHOICE, 0, 1, 1, 0, k_music_l, ap_videos, have_videos, 0, 0 },   /* r322 */
    { "dialog", "DIALOGUE", "PROTOTYPE: ITS OWN RECORDINGS OF 22 SPOKEN LINES IN THE MISSIONS; THE OTHER LINES STAY RETAIL'S (FROM THE NEXT LINE)",
      PG_SPEC, K_CHOICE, 0, 1, 1, 0, k_music_l, ap_dialog, dpl_dialog_have, 0, 0, 0, NULL },   /* port (12-24): only with the files; default RETAIL = the initializer; SAVED */
    { "shadowmode", "SHADOWS", "BLOB ONLY: JUST THE SOFT SPOT UNDER EACH CAR (CHEAP); OFF: NONE AT ALL",
      PG_PERF, K_CHOICE, 0, 2, 1, 0, k_shadow_l, ap_shadows, always, 0, 0 },
    { "fastshadow", "FAST SHADOWS", "ON: A CHEAPER LOOK, NOT THE FULL SHADOWS; ACTS ONLY WITH SHADOWS FULL (PERFORMANCE PAGE)",
      PG_SPEC, K_BOOL, 0, 1, 1, 1, NULL, ap_fastshadow, have_fastshadow, 0, 0, 0, NULL },   /* R457 (11-22); SAVED */
    { "shadowdist", "SHADOW DISTANCE", "SKIPS FAR SHADOW VOLUMES; YOUR CAR KEEPS ITS SHADOW",
      PG_PERF, K_CHOICE, 0, 3, 1, 0, k_sdist_l, ap_shadowdist, have_shadowdist, 0, 0, 0, NULL },   /* R458 SHADOW DISTANCE; SAVED */
    { "bldshadow", "BUILDING SHADOWS", "OFF: BUILDINGS AND STREET OBJECTS CAST NO SHADOWS; ACTS ONLY WITH SHADOWS FULL",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_bldshadow, have_bldshadow, 0, 0, 0, NULL },   /* R459 (11-26); SAVED; default ON */
    { "carshadow", "CAR SHADOWS", "OFF: NO CAR SHADOWS; PLAYER ONLY: JUST YOUR CAR; ACTS ONLY WITH SHADOWS FULL",
      PG_PERF, K_CHOICE, 0, 2, 1, 0, k_carshadow_l, ap_carshadow, have_carshadow, 0, 0, 0, NULL },   /* R459 (11-26); SAVED; default ALL; R460: + PLAYER ONLY */
    { "drawdist", "DRAW DISTANCE", "OBJECTS FARTHER THAN THIS AREN'T DRAWN; BELOW 300 THEY POP IN",
      PG_PERF, K_CHOICE, 0, 3, 1, 0, k_far_l, ap_far, have_cullmax, 0, 0 },
    { "reflections", "REFLECTIONS", "OFF: NO ENVIRONMENT REFLECTIONS ON CARS, WINDOWS, BUILDINGS OR THE ROAD (GPU ONLY)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_reflect, have_reflect, 0, 0 },
    { "particles", "PARTICLES", "OFF: NO SMOKE, SPARKS OR AMBIENT EFFECTS DRAWN (THEY COME BACK AS THEY ARE)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_particles, have_particles, 0, 0 },
    { "particledist", "PARTICLE DISTANCE", "HOW FAR AWAY EFFECTS STILL SHOW; SHORTER: FEWER AMBIENT EFFECTS",
      PG_PERF, K_CHOICE, 0, 2, 1, 0, k_pfar_l, ap_pfar, always, 0, 0 },
    { "lodbudget", "FULL-DETAIL OBJECTS (LOD)", "OBJECTS A FRAME AT FULL DETAIL; THE REST USE LOW-DETAIL MODELS",
      PG_PERF, K_INT, 0, 60, 5, 30, NULL, ap_lodbudget, always, 0, 0 },
    { "lowlodhigh", "LOW-LOD STATICS AT HIGH LOD", "OFF: FAR STATIC OBJECTS KEEP THEIR LOW-DETAIL MODEL",
      PG_SPEC, K_BOOL, 0, 1, 1, 0, NULL, ap_lowlod, have_tw, 0, 0 },
    { "softshadows", "SOFT SHADOWS", "OFF: HARD-EDGED SHADOWS (CHEAPER)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_softsh, have_tw, 0, 0 },
    { "worldlight", "WORLD LIGHTING", "FLAT / SOFT: NO TIME-OF-DAY SUN SHADING ON THE CITY (A TEST: LOOKS FLAT)",
      PG_SPEC, K_CHOICE, 0, 2, 1, 0, k_wlight_l, ap_wlight, always, 0, 0 },
    { "flatlight", "FLAT LIGHTING", "NO BAKED SHADING OR TIME-OF-DAY TINT: TEXTURES AT ONE BRIGHTNESS (SHADOWS OFF FOR NONE)",
      PG_SPEC, K_CHOICE, 0, 3, 1, 0, k_flat_l, ap_flat, have_flat, 0, 0 },
    { "timeofday", "TIME OF DAY", "HOLDS THE CLOCK AT THIS HOUR (GAME: THE GAME'S OWN CLOCK RUNS)",
      PG_SPEC, K_CHOICE, 0, 8, 1, 0, k_tod_l, ap_tod, always, 0, 0 },
    { "sky", "SKY", "OFF: NO SKY DOME, CLOUDS, SUN OR MOON (BLACK SKY); THE ROWS BELOW: EACH ALONE",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_sky, have_sky, 0, 0 },
    { "skydome", "  SKY DOME", "OFF: NO SKY DOME (THE SKY'S COLOUR GRADIENT)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_skydome, have_sky, 0, 0 },
    { "skyclouds", "  CLOUDS", "OFF: NO CLOUD LAYER",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_skyclouds, have_sky, 0, 0 },
    { "skysun", "  SUN AND MOON", "OFF: NO SUN OR MOON IN THE SKY",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_skysun, have_sky, 0, 0 },
    { "lampglow", "LAMP GLOWS", "OFF: NO GLOWING HALOS AROUND STREET AND BUILDING LAMPS (AT NIGHT)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_lampglow, have_lampglow, 0, 0 },
    { "carglow", "CAR LIGHT GLOWS", "OFF: NO GLOWS AROUND THE CARS' HEADLIGHTS AND TAIL LIGHTS",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_carglow, have_carglow, 0, 0 },
    { "walllight", "LAMP LIGHT ON WALLS", "OFF: STREET LAMPS AND LIT SIGNS DON'T LIGHT UP WALLS AND STREETS AT NIGHT",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_walllight, have_walllight, 0, 0 },
    { "floorlight", "LAMP LIGHT ON FLOORS", "OFF: NO LAMP LIGHT POOLS ON STREETS (THE GROUND'S BAKED LIGHT; TEST)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_floorlight, have_floorlight, 0, 0 },
    { "vclamp", "LIGHT CLAMP AS XBOX", "ON: LIGHT ON WALLS AND STREETS NO BRIGHTER THAN ON THE XBOX; OFF: THE OLD OVERBRIGHT LIGHT",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_vclamp, have_vclamp, 0, 0 },
    { "projw", "PROJECTIVE TEXTURES ONLY WHERE WRITTEN", "ON: TEXTURES READ THE FAST WAY EXCEPT THE HEADLIGHT'S (SAME PICTURE); OFF: EVERY TEXTURE PROJECTIVE (SLOWER)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_projw, have_projw, 0, 0 },   /* gxm18 */
    { "zbiasm", "DECAL DEPTH BIAS", "WINDOWS, GRAFFITI AND OTHER DECALS ON WALLS DRAWN IN FRONT OF THE WALL; OFF: THEY FLICKER INTO IT. GXM: THE GPU'S BIAS; VIEWPORT: THE XBOX'S EXACT DEPTH STEP; TEST: DECALS ALWAYS ON TOP",
      PG_PORT, K_CHOICE, 0, 3, 1, 2, k_zbias_l, ap_zbias, have_zbias, 0, 0 },   /* gxm23, gxm24, gxm25 default VIEWPORT (R426)  key zbiasm (R426): the old zbias=0..4 meant OFF XBOX X4 X16 NEGATED */
    { "zbiasu", "DECAL BIAS UNITS", "HOW FAR DECALS ARE PULLED IN FRONT OF THEIR WALL (TIMES THE XBOX'S); TOO MUCH: DECALS SHOW THROUGH THINGS IN FRONT",
      PG_PORT, K_CHOICE, 0, 5, 1, 0, k_zbiasu_l, ap_zbiasu, have_zbiasu, 0, 0 },   /* gxm24, gxm25 default X1 (R426) */
    { "zbiasf", "DECAL BIAS SLOPE", "THE EXTRA PULL FOR WALLS SEEN EDGE-ON (TIMES THE XBOX'S); X0: NONE",
      PG_PORT, K_CHOICE, 0, 5, 1, 1, k_zbiasf_l, ap_zbiasf, have_zbiasf, 0, 0 },   /* gxm24 */
    { "volbias", "SHADOW VOLUME BIAS", "BUILDING AND CAR SHADOWS MOVED TOWARD THE EYE IN DEPTH; A WALL THAT FLICKERS DARK / BRIGHT IN THE SUN: TRY NEAR. TOO MUCH: SHADOWS GO MISSING. FAR: A TEST",
      PG_PORT, K_CHOICE, 0, 6, 1, 0, k_volbias_l, ap_volbias, have_volbias, 0, 0, 0, NULL },   /* GPU backend (12-15): gxm79; saved; default OFF = the initializer; the global holds the row's 0..6 */
    { "freuse", "FRAGMENT UNIFORM REUSE", "ON: A DRAW WHOSE COLOUR CONSTANTS EQUAL THE LAST ONE'S SKIPS THE UPLOAD (SAME PICTURE, LESS GPU-CORE WORK); VERIFY: CHECKS IT, SLOWER",
      PG_PERF, K_CHOICE, 0, 2, 1, 1, k_freuse_l, ap_freuse, have_freuse, 0, 0 },   /* gxm26 C1; default ON since 11-16 (R444 t5: render -0.78 ms, exact; gxm39) */
    { "aelide", "ALPHA TEST ELISION", "ON: DRAWS WHOSE ALPHA TEST CAN'T FAIL ARE DRAWN WITHOUT IT (SAME PICTURE). ON AND COUNT TURN DRAW SERIES' SHORT PATH OFF: COSTS CORE 1 TIME, USUALLY SLOWER",
      PG_PERF, K_CHOICE, 0, 2, 1, 0, k_aelide_l, ap_aelide, have_aelide, 0, 0, 0, NULL },   /* gxm46 (R449, 11-17): default 0 = dpl_atest_elide's initializer; SAVED */
    { "gputime", "GPU TIME", "ON: THE LOG GIVES THE GPU TIME A FRAME ON ITS PRESENT LINE (EACH SCENE TIMED WHEN THE GPU FINISHES IT)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_gputime, have_gputime, 0, 0 },   /* gxm28 */
    { "skipundrawn", "UNDRAWN TARGET DRAWS", "SKIP A SCREEN DRAW THAT READS AN OFFSCREEN TARGET THE PORT DOES NOT DRAW (THE GLOW, UNLESS SPEED BLUR + GLOW IS ALL): ALL / ANY OF ITS TEXTURES",
      PG_PERF, K_CHOICE, 0, 2, 1, 2, k_skipundrawn_l, ap_skipundrawn, have_skipundrawn, 0, 0 },   /* gxm28; gxm30 default ANY */
    { "ownglow", "GLOW", "SUNLIT WALLS, CARS AND LAMPS GLOW OVER THEIR EDGES, AS ON THE XBOX. IN PLAY ONLY, OFF IN MENUS. COSTS GPU TIME. FIRST ON: SHADERS COMPILE",
      PG_SPEC, K_BOOL, 0, 1, 1, 0, NULL, ap_ownglow, have_glowreal, 0, 0, 0, NULL },   /* GPU backend (12-24): gxm108; NOT EXACT, default OFF; SAVED */
    { "ownblur", "SPEED BLUR", "AT SPEED THE LEFT AND RIGHT OF THE PICTURE STREAK OUTWARD, AS ON THE XBOX. IN PLAY ONLY, OFF IN MENUS. ON BY DEFAULT. COSTS GPU TIME AT SPEED ONLY",
      PG_SPEC, K_BOOL, 0, 1, 1, 1, NULL, ap_ownblur, have_glowreal, 0, 0, 0, NULL },   /* GPU backend (12-24): gxm108; NOT EXACT, default ON since gxm109 (the user); SAVED */
    { "glowreal", "SPEED BLUR + GLOW", "DRAWS THE GAME'S OWN BLUR AT SPEED (SPEED BLUR) AND ITS LIGHT GLOW TOO (ALL): MORE GPU TIME",
      PG_DBG, K_CHOICE, 0, 2, 1, 0, k_glowreal_l, ap_glowreal, have_glowreal, 0, 0, 0 },   /* gxm31 */
    { "lightglow", "LIGHT GLOWS", "OFF: NO GLOW EFFECTS AROUND THE SUN AND LIGHTS",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_lglow, never, 0, 0 },
    { "physmemo", "PHYSICS MEMO", "REUSES COLLISION RESULTS THAT REPEAT (THE SAME AS RECOMPUTING, FASTER)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_physmemo, have_physmemo, 0, 0 },
    { "carsmoke", "CAR SMOKE", "OFF: NO SMOKE FROM THE CARS (TYRES, EXHAUST, DAMAGE); OTHER EFFECTS STAY",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_carsmoke, have_fx, 0, 0 },
    { "tyresmoke", "  TYRE SMOKE", "OFF: NO SMOKE FROM SPINNING OR SKIDDING TYRES",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_tyresmoke, have_fx, 0, 0 },
    { "enginesmoke", "  ENGINE SMOKE", "OFF: NO SMOKE FROM DAMAGED ENGINES",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_enginesmoke, have_fx, 0, 0 },
    { "exhaustsmoke", "  EXHAUST SMOKE", "OFF: NO SMOKE BY THE REAR BUMPER (THE EXHAUST, MOST LIKELY)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_exhaustsmoke, have_fx, 0, 0 },
    { "bloom", "GLOW EFFECT", "OFF: NO GLOW / BLOOM OVER THE PICTURE (THE BRIGHT HAZE AROUND LIGHT AREAS)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_bloom, never, 0, 0 },
    { "glowpasses", "GLOW BLUR PASSES", "FEWER PASSES: SHARPER, CHEAPER GLOW (GPU)",
      PG_PERF, K_INT, 1, 4, 1, 4, NULL, ap_glow, have_tw, 0, 0 },
    { "menuaccess", "OPEN THIS MENU", "OFF: SELECT + CIRCLE AND THE CORNER TAP DO NOTHING; TURN IT BACK ON IN SPECIAL CONFIGURATIONS",
      PG_PORT, K_CHOICE, 0, 2, 1, 0, k_access_l, ap_access, always, 0, 0 },   /* r329 */
    { "menulevel", "MENU PAGES", "ESSENTIAL: WITHOUT THE NATIVE, DEBUG AND DEV TABLE PAGES (THEIR SETTINGS STAY AS THEY ARE). FROM THE NEXT TIME THIS MENU OPENS",
      PG_PORT, K_CHOICE, 0, 1, 1, 0, k_mlevel_l, ap_mlevel, always, 0, 0, 0, NULL },   /* port (12-24); default FULL = the initializer; SAVED */
    { "shaderboot", "COMPILE SHADERS AT BOOT", "ON: A NEW EBOOT'S FIRST START COMPILES ALL KNOWN SHADERS FIRST (CIRCLE STOPS)",
      PG_PORT, K_BOOL, 0, 1, 1, 1, NULL, ap_shaderboot, have_shaderboot, 0, 0, 0, NULL },   /* R457 (11-22); SAVED; ON by default since 12-26 */
    { "logfile", "LOG FILE", "OFF: ONLY ERRORS, FREEZE REPORTS AND THE CHASE LOG GO TO DPL.LOG ON THE CARD (FEWER CARD WRITES)",
      PG_PORT, K_BOOL, 0, 1, 1, 0, NULL, ap_logfile, have_logfile, 0, 0 },   /* r332 */
    { "logahead", "LOG SPACE AHEAD", "NEXT START. ON: THE GAME STARTS ABOUT 1 S LATER (ONCE IN A WHILE 10 S) AND GIVES DPL.LOG ITS SPACE THEN, SO THE CARD SHOULD STOP THE GAME LESS OFTEN IN PLAY",
      PG_PORT, K_BOOL, 0, 1, 1, 0, NULL, ap_logahead, have_logahead, 0, 0, 0, NULL },   /* PO-21 (port, 12-14); SAVED; read at boot */
    { "osd", "SHOW FRAME RATE", "FPS AND FRAME TIME IN THE TOP-LEFT CORNER",
      PG_PORT, K_BOOL, 0, 1, 1, 0, NULL, ap_osd, always, 0, 0 },
    { "picture", "PICTURE", "NATIVE: DRAWN AT 960X544, NO BARS. 640X480: SCALED UP. 4:3: GAME'S BARS",
      PG_PORT, K_CHOICE, 0, 2, 1, 0, k_pic_l, ap_picture, always, 0, 0, 1 },
    { "rscale", "RENDER SCALE IN GAME", "NATIVE PICTURE: DRAWN SMALLER, STRETCHED (LESS GPU). DYNAMIC: AS NEEDED",
      PG_PORT, K_CHOICE, 0, 5, 1, 0, k_rs_game_l, ap_rs_game, always, 0, 0 },
    { "rscalemenu", "RENDER SCALE IN MENUS", "THE FRONT-END MENUS AND THE PAUSE MENU: THE SIZE THEY ARE DRAWN AT",
      PG_PORT, K_CHOICE, 0, 3, 1, 0, k_rs_menu_l, ap_rs_menu, always, 0, 0 },
    { "menufps", "MENU FRAME RATE", "30: MENUS AND THE PAUSE MENU AT 30 FPS (LESS HEAT AND BATTERY). THE GAME ITSELF IS NOT CHANGED",
      PG_PORT, K_INT, 30, 60, 30, 30, NULL, ap_menufps, always, 0, 0, 0, NULL },   /* GPU backend (12-16): gxm86; saved; default 60 = the initializer */
    { "corelayout", "CORE LAYOUT", "NOW: RENDER CORE {R}, WORKER {W}, MUSIC AND HELPERS {M} (CORE 3 NEEDS CAPUNLOCKER)",
      PG_PORT, K_CHOICE, 0, 1, 1, 1, k_layout_l, ap_layout, have_cores, 0, 0 },
    { "core3", "CORE 3 (CAPUNLOCKER)", "THE 4TH CORE IS FOR THE SYSTEM - THE CAPUNLOCKER PLUGIN LETS THE GAME USE IT",
      PG_PORT, K_INFO, 0, 2, 1, 0, k_cpu3_l, NULL, have_cores, 0, 0, 0, cpu3_state },
    { "overlap", "OVERLAP WINDOW", "FRAME ONLY: SAFER. HAND-OFF: THE FRAME START RUNS BESIDE THE DRAWS",
      PG_PORT, K_CHOICE, 0, 3, 1, 0, k_window_l, ap_window, have_window, 0, 0 },   /* r218: FRAME AND TICKS by default */
    { "dpmenus", "DRAW PASSES IN MENUS", "GAME CORE: MENUS AND THE PAUSE MENU RUN THEIR DRAW PASSES ON THE GAME CORE (THE OLD WAY)",
      PG_PORT, K_CHOICE, 0, 1, 1, 0, k_dpmenus_l, ap_dpmenus, have_dpmenus, 0, 0 },   /* GPU backend (12-18, ADD96 BA295, the user): default AS SET ABOVE = dpl_offload.c's initializer 0 */
    { "gxd", "DRAW PATH", "GXM DIRECT: THE GAME'S DRAWS GO STRAIGHT TO THE GPU, NOT THROUGH THE GL CALLS",
      PG_PORT, K_CHOICE, 0, 1, 1, 0, k_gxd_l, ap_gxd, always, 0, 0 },
    { "vsremap", "VERTEX CONSTANTS PACKED", "ON: A DRAW SENDS ONLY THE CONSTANTS ITS SHADER READS; FIRST ON: SHADERS COMPILE",
      PG_PORT, K_BOOL, 0, 1, 1, 1, NULL, ap_vsremap, have_vsremap, 0, 0, 0, NULL },   /* PO-7 (11-30): gxm58 B2; SAVED */
    { "roadrefl", "ROAD REFLECTIONS", "AT NIGHT THE ROAD (AND SIDEWALKS, PARKING LOTS) MIRRORS THE LIGHTS; COSTS GPU TIME. FIRST ON: SHADERS COMPILE",
      PG_SPEC, K_CHOICE, 0, 2, 1, 0, k_roadrefl_l, ap_roadrefl, always, 0, 0, 0, NULL },   /* GPU backend (12-22): gxm93; NOT EXACT, default OFF; SAVED; value 2: gxm97 */
    { "movielight", "MOVIE LIGHT", "SUN, SKY AND COLOURS AS IN THE GAME'S MOVIES, BY DAY. GOES WITH RAIN AND SNOW TOO: THEIR GREY SKY, WARMER LIGHT. NOT IN THE GARAGE OR CUTSCENES. FIRST ON: SHADERS COMPILE",
      PG_SPEC, K_BOOL, 0, 1, 1, 0, NULL, ap_movielight, always, 0, 0, 0, NULL },   /* port (12-26); NOT EXACT, default OFF; SAVED */
    { "saturation", "SATURATION", "HOW STRONG THE COLOURS ARE. THE GAUGES AND TEXTS STAY AS THEY ARE. NOT IN THE GARAGE OR CUTSCENES. CHANGES AT ONCE (THE FIRST TIME A SHADER COMPILES)",
      PG_SPEC, K_CHOICE, 0, 4, 1, 2, k_satur_l, ap_saturation, always, 0, 0, 0, NULL },   /* port (12-26); NOT EXACT, default GAME; SAVED */
    { "nightlight", "NIGHT LIGHT", "HOW DARK OR BRIGHT THE NIGHT IS. LAMPS, WINDOWS AND HEADLIGHTS KEEP THEIR LIGHT. BY DAY IT CHANGES NOTHING. ALSO WITH RAIN AND SNOW",
      PG_SPEC, K_CHOICE, 0, 4, 1, 2, k_nightl_l, ap_nightlight, always, 0, 0, 0, NULL },   /* port (12-26); NOT EXACT, default GAME; SAVED */
    { "rain", "WEATHER", "RAIN: WET GROUND. SNOW: SNOWY GROUND. GREY SKY; NOT IN THE GARAGE OR CUTSCENES; FALLS UNDER BRIDGES TOO. FIRST ON: SHADERS COMPILE",
      PG_SPEC, K_CHOICE, 0, 2, 1, 0, k_rain_l, ap_rain, always, 0, 0, 0, NULL },   /* GPU backend (12-23): gxm97; value 2: gxm100; NOT EXACT, default OFF; SAVED */
    { "wheelfx", "WHEEL SPRAY + TRACKS", "WITH RAIN OR SNOW: THE WHEELS THROW UP WATER OR SNOW AND LEAVE TRACKS (ALL FOUR; YOUR CAR AND THE NEAREST THREE)",
      PG_SPEC, K_BOOL, 0, 1, 1, 1, NULL, ap_wheelfx, always, 0, 0, 0, NULL },   /* GPU backend (12-23): gxm100; default ON; SAVED */
    { "vitabtn", "VITA BUTTON ICONS", "ON: PLAYSTATION BUTTONS IN THE TEXTS, THE VITA'S TOUCH SPOTS FOR L2 R2 L3 R3, A VITA AS THE SAVE ICON. OFF: THE XBOX ICONS. CHANGES AT ONCE",
      PG_SPEC, K_BOOL, 0, 1, 1, 1, NULL, ap_vitabtn, always, 0, 0, 0, NULL },   /* port (12-24): pictures only; default ON = the initializer; SAVED */
    { "carmirror", "CARS IN THE WET ROAD", "WITH WEATHER = RAIN: YOUR CAR AND THE NEAREST THREE ARE MIRRORED WHERE THEY STAND. A TEST, COSTS A LITTLE GRAPHICS TIME. CHANGES AT ONCE",
      PG_SPEC, K_BOOL, 0, 1, 1, 0, NULL, ap_carmirror, always, 0, 0, 0, NULL },   /* GPU backend (12-24): gxm102; NOT EXACT, default OFF; SAVED */
    { "snowlvl", "SNOW ON THE GROUND", "HOW WHITE THE GROUND IS WITH WEATHER = SNOW. 1 IS THE CHEAPEST. 2 TO 4 COMPILE SHADERS THE FIRST TIME: NO SNOW ON THE GROUND UNTIL THEN",
      PG_SPEC, K_CHOICE, 0, 3, 1, 0, k_snowlvl_l, ap_snowlvl, always, 0, 0, 0, NULL },   /* GPU backend (12-24): gxm100; default 1 LIGHT since gxm101 (the user's pick); SAVED */
    { "snowday", "SNOW BY DAY", "HOW BRIGHT THE SNOW ON THE GROUND IS BY DAY. AS AT NIGHT: AS BRIGHT AS IT LOOKS AT NIGHT. BRIGHTEST: NEARLY WHITE. AT NIGHT IT CHANGES NOTHING. CHANGES AT ONCE",
      PG_SPEC, K_CHOICE, 0, 3, 1, 1, k_snowday_l, ap_snowday, always, 0, 0, 0, NULL },   /* GPU backend (12-24): gxm109; default AS AT NIGHT; SAVED */
    { "splashr", "WATER FROM THE WHEELS", "HOW MUCH WATER THE WHEELS THROW UP IN THE RAIN. CHANGES AT ONCE",
      PG_SPEC, K_CHOICE, 0, 2, 1, 0, k_splash_l, ap_splashr, always, 0, 0, 0, NULL },   /* GPU backend (12-24): gxm100; default A FEW since gxm101 (the user's pick); SAVED */
    { "splashs", "SNOW FROM THE WHEELS", "HOW MUCH SNOW THE WHEELS THROW UP. B GOES WITH THE SPEED: AS A BELOW 18 MPH (29 KM/H), ALL OF IT FROM 45 MPH (72 KM/H). CHANGES AT ONCE",
      PG_SPEC, K_CHOICE, 0, 2, 1, 1, k_splash_l, ap_splashs, always, 0, 0, 0, NULL },   /* GPU backend (12-24): gxm100; default B MANY; SAVED */
    { "roadstr", "ROAD REFLECTION STRENGTH", "HOW MUCH LIGHT THE WET ROAD MIRRORS. STRONG: TWICE AS MUCH, BRIGHT SPOTS CAN TURN WHITE. NOTHING TO COMPILE",
      PG_SPEC, K_CHOICE, 0, 1, 1, 1, k_roadstr_l, ap_roadstr, always, 0, 0, 0, NULL },   /* GPU backend (12-22): gxm94; default LIGHT = R477's; SAVED */
    { "hdmodels", "HD MODELS", "OUR OWN MODELS OF TK (1978) AND HIS FIRST CAR, NEAR ONES ONLY. NEEDS THE FILE HDMODELS.BIN IN UX0:DATA/DPLVITA/HD. A TEST: CAN COST FRAMES",
      PG_SPEC, K_CHOICE, 0, 3, 1, 0, k_hdmodels_l, ap_hdmodels, always, 0, 0, 0, NULL },   /* port (12-26); NOT EXACT, default OFF; SAVED */
    { "hdpaint", "HD CAR PAINTWORK", "THE PICTURES ON THE OUTSIDE OF THE HD CAR. NEW: FINER PAINT, TRIM, LIGHTS AND WHEELS. FIRST: AS IN THE FIRST TEST. NEEDS HD MODELS WITH THE CAR",
      PG_SPEC, K_CHOICE, 0, 1, 1, 0, k_hdpaint_l, ap_hdpaint, always, 0, 0, 0, NULL },   /* port (12-27); default NEW; SAVED */
    { "carenv", "CAR REFLECTIONS", "WHAT THE CARS' PAINT, CHROME AND GLASS MIRROR. GAME: ONE FIXED PICTURE. REAL: THE SKY AND STREET AROUND THEM. COSTS GPU TIME. FIRST ON: SHADERS COMPILE",
      PG_SPEC, K_CHOICE, 0, 2, 1, 0, k_carenv_l, ap_carenv, always, 0, 0, 0, NULL },   /* port (12-26); NOT EXACT, default GAME; SAVED */
    { "roadshine", "ROAD SHINE", "HOW STRONGLY ROADS (AND WATER) SHINE IN THE LIGHT. GAME: AS THE GAME HAS IT. STRONG: TWICE, EXTRA: THREE TIMES; STILL WEAKER AT NIGHT AND DUSK. COSTS NOTHING",
      PG_SPEC, K_CHOICE, 0, 2, 1, 1, k_roadshine_l, ap_roadshine, always, 0, 0, 0, NULL },   /* GPU backend (12-24): gxm107; default GAME = writes nothing; SAVED */
    { "psfast", "PIXEL SHADERS FAST", "ON: PIXEL SHADERS AT HALF PRECISION (THE NFSC PORT'S); MAY CHANGE THE PICTURE; FIRST ON: SHADERS COMPILE",
      PG_PORT, K_BOOL, 0, 1, 1, 1, NULL, ap_psfast, always, 0, 0, 0, NULL },   /* GPU backend (12-21): gxm92; NOT EXACT, default OFF; SAVED */
    { "fogkey", "FOG KEYED SHADERS", "ON: A PIXEL SHADER HOLDS ONLY THE FOG THE GAME USES (SAME PICTURE, LESS GPU TIME); COMPILES IN THE BACKGROUND THE FIRST TIME",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_fogkey, always, 0, 0, 0, NULL },   /* GPU backend (12-23, BA379): gxm96; default ON = the initializer; EXACT; SAVED */
    { "wetold", "WET ROAD SHADER (TEST)", "AS R479: THE FIRST, SLOWER ONE, FOR WET ROAD WITHOUT RAIN. PROJECTED: THE NEW ONE, ANOTHER WAY TO READ THE PICTURE",
      PG_DBG, K_CHOICE, 0, 2, 1, 0, k_wetold_l, ap_wetold, always, 0, 0, 0, NULL },   /* GPU backend (12-23): gxm97; SAVED */
    { "viewrec", "DRAW RECORDS NATIVE", "ON: THE INSTANCES' DRAW RECORDS ARE BUILT WITH NATIVE CODE (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_viewrec, have_viewrec, 0, 0 },   /* M6 (12-21, BA332): default ON since R474 (BA335) = the initializer; read at each call */
    { "hudev", "HUD EVENTS NATIVE", "ON: THE MAP MARKERS, GAUGE AND DIGITS ARE UPDATED WITH NATIVE CODE (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_hudev, have_hudev, 0, 0 },   /* M6 (12-22, BA336 5): read at each call */   /* default ON since R475 (BA344) = the initializer */
    { "occnat", "OCCLUSION SHAPES NATIVE", "ON: THE BUILDINGS THAT HIDE OTHER THINGS ARE CHOSEN WITH NATIVE CODE (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_occnat, have_occnat, 0, 0 },   /* M6 (12-22, BA371): default ON since R479 = the initializer (BA374); read at each call */
    { "drseries", "DRAW SERIES", "ON: A DRAW WITH THE SAME LOOK AS THE ONE BEFORE SHARES ITS SET-UP. COUNT: COUNTED ONLY. VERIFY: CHECKED, SLOWER",
      PG_PORT, K_CHOICE, 0, 3, 1, 3, k_drseries_l, ap_drseries, have_drseries, 0, 0, 0, NULL },   /* port (12-11): gxm69; saved; default ON since 12-14 */
    { "drdoor", "SERIES DOOR", "ON: A REPEATED DRAW OF A SERIES SKIPS THE DRAW CALL (EXACT, LESS DRAW CORE WORK). VERIFY: CHECKED, SLOWER. NEEDS SETUP FAST AND DRAW SERIES ON",
      PG_PORT, K_CHOICE, 0, 2, 1, 2, k_drdoor_l, ap_drdoor, have_drdoor, 0, 0, 0, NULL },   /* port (12-14): gxm75 + MA-23; saved; default 2 = the initializer; the global holds the row's 0..2; since 12-15 */
    { "flaretest", "FLARE TEST", "THE SUN AND MOON GLOW. GPU: THE GLOW SHOWS WHERE THE SKY IS OPEN, AS ON THE XBOX. FORCED FULL: A CHECK, THE GLOW EVEN BEHIND BUILDINGS. OFF: NO GLOW, AS BEFORE",
      PG_PORT, K_CHOICE, 0, 2, 1, 1, k_flaretest_l, ap_flaretest, have_flaretest, 0, 0, 0, NULL },   /* GPU backend (12-14): gxm78; saved; default GPU = the initializer, user 12-15 (ADD96 BA40); the global holds the row's 0..2 */
    { "sertex", "SERIES TEXTURE", "DRAWS THAT DIFFER ONLY IN THEIR TEXTURE STAY IN ONE DRAW SERIES (FEWER STEPS ON THE DRAW CORE, THE SAME PICTURE). ON + SIZE: ALSO TEXTURES OF ANOTHER SIZE. COUNT: ONLY COUNTS THEM. NEEDS DRAW SERIES ON",
      PG_PORT, K_CHOICE, 0, 3, 1, 2, k_sertex_l, ap_sertex, have_sertex, 0, 0, 0, NULL },   /* GPU backend (12-15): gxm80; saved; default OFF = the initializer; the global holds the row's 0..2 */
    { "tickmode", "TICK THREAD", TICKMODE_HELP,
      PG_PORT, K_CHOICE, 0, TICKMODE_MAX, 1, 0, k_tickmode_l, ap_tickmode, have_tickmode, 0, 0 },
    { "tickoverlap", "  ALLOW OVERLAP", "OFF: ON'S BATCHES ALWAYS RUN BEFORE THE FRAME. ON: THEY OVERLAP IT (UNSAFE: FREEZES)",
      PG_PORT, K_BOOL, 0, 1, 1, 0, NULL, ap_tickoverlap, have_tickwarm, 0, 0, 1 },   /* r263: sync, so OFF applies at boot */
    { "tickmid", "  MID-FRAME TICK START", "ON: THE BATCH STARTS AFTER THE FRAME'S GAME UPDATE, BESIDE THE REST OF THE FRAME",
      PG_PORT, K_BOOL, 0, 1, 1, 0, NULL, ap_tickmid, have_tickmid, 0, 0 },   /* r278 */
    { "deferupdate", "  DEFER GAME UPDATE", "ON: THE GAME UPDATE RUNS IN THE TICK BATCH ON CORE 2, NOT IN THE FRAME (A TEST)",
      PG_PORT, K_BOOL, 0, 1, 1, 0, NULL, ap_deferupd, have_deferupd, 0, 0 },
    { "tickwarm", "  TICK WARM-UP", "ON: THIS MANY LEARNED BATCHES RUN BEFORE THE FRAME FIRST, THEN THEY OVERLAP IT",
      PG_PORT, K_CHOICE, 0, 3, 1, 2, k_tickwarm_l, ap_tickwarm, have_tickwarm, 0, 0 },
    { "tickrewarm", "  TICK RE-WARM", "ON: AFTER A MISS, THIS MANY BATCHES RUN BEFORE THE FRAME AGAIN (THEN THEY OVERLAP)",
      PG_PORT, K_CHOICE, 0, 2, 1, 0, k_rewarm_l, ap_rewarm, have_rewarm, 0, 0 },
    { "tickwarmmiss", "  WARM-UP MISSES ALLOWED", "ON: THE FIRST WARM-UP MAY END WITH THIS MANY MISSES IN ITS LAST BATCHES",
      PG_PORT, K_CHOICE, 0, 2, 1, 0, k_warmmiss_l, ap_warmmiss, have_warmmiss, 0, 0 },
    { "regionjoin", "  DRAW PASSES FIRST", "ON: EACH BATCH WAITS FOR THE DRAW PASSES (OFF: THE WORLD STOPS STREAMING)",
      PG_PORT, K_BOOL, 0, 1, 1, 1, NULL, ap_regionjoin, have_regionjoin, 0, 0 },
    { "snapage", "  SNAPSHOT AGING", "OFF: LEARNED PAGES STAY UNTIL THE SNAPSHOT IS FULL; 60: DROPPED WHEN UNUSED (OLD RULE)",
      PG_PORT, K_CHOICE, 0, 1, 1, 0, k_snapage_l, ap_snapage, have_snapage, 0, 0 },
    { "snapw", "  SNAPSHOT SIZE", "THE MOST PAGES THE TICK'S SNAPSHOT HOLDS (EACH COSTS COPIES EVERY BATCH)",
      PG_PORT, K_CHOICE, 0, 2, 1, 2, k_snapw_l, ap_snapw, have_snapw, 0, 0 },
    { "freshok", "  FRESH BLOCKS OK", "ON: A WRITE TO MEMORY THE BATCH JUST ALLOCATED IS NOT A MISS (A TEST)",
      PG_PORT, K_BOOL, 0, 1, 1, 0, NULL, ap_freshok, have_freshok, 0, 0 },
#if defined(DPL_LAYOUT_INLINE)
    /* r310 inline layout: the game thread by default, under its own key (an own-core setting saved by the normal builds
     * does not carry over) */
    { "drawpasses_i", "DRAW PASSES OFF CORE 0", "SYNC: A TEST (NO GAIN). ON: CORE {R} RUNS THEM. OWN CORE: CORE {D}, {R} DRAWS",
      PG_PORT, K_CHOICE, 0, 3, 1, 0, k_offload_l, ap_offload, have_offload, 0, 0, 1 },
#else
    { "drawpasses", "DRAW PASSES OFF CORE 0", "SYNC: A TEST (NO GAIN). ON: CORE {R} RUNS THEM. OWN CORE: CORE {D}, {R} DRAWS",
      PG_PORT, K_CHOICE, 0, 3, 1, 3, k_offload_l, ap_offload, have_offload, 0, 0, 1 },   /* r218: OWN CORE by default (sync: on once the game can) */
#endif
    { "rgguard", "  FLICKER FIX (OWN CORE)", "ON: THE GAME'S OWN D3D CALLS WAIT FOR THE DRAW PASSES ON CORE {D} (OFF: THE OLD FLICKER)",
      PG_PORT, K_BOOL, 0, 1, 1, 1, NULL, ap_rgguard, have_rgguard, 0, 0 },   /* r268 */
    { "vcstream", "VERTEX CACHE BY STREAM", "ON: ONE CACHE ENTRY A VERTEX STREAM ON THE RENDER THREAD (OFF: ONE AN INPUT, THE OLD)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_vcstream, have_vcstream, 0, 0 },   /* r275 */
    { "k0memo", "K0 DRAW MEMO", "ON: THE CITY'S FIXED MESHES (BLOCK K0) SKIP THE INDEX SCAN AND VERTEX CACHE LOOK-UP ON THE RENDER THREAD (TEST, CORE 1)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_k0memo, always, 0, 0 },   /* GPU backend (12-16): gxm88; saved; default 1 = the initializer (12-17, BA187) */
    { "pscdedup", "COMBINER DEDUP", "ON: A DRAW'S PIXEL COMBINER CONSTANTS ARE NOT COPIED AGAIN WHEN UNCHANGED (OFF: ALWAYS COPIED)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_pscdedup, have_pscdedup, 0, 0 },   /* r282 (gxm4) */
    { "cowbench", "COW BENCH (RUN ONCE)", "ON: MEASURES THE PAGE COPY / COMPARE / MERGE TIMES ONCE, INTO THE LOG (EXPERIMENT BUILD)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_cowbench, have_cowbench, 0, 0 },   /* r285 (M3) */
    { "texskip", "SKIP SAME TEXTURE", "ON: THE DRAW PASSES SKIP A TEXTURE BIND THAT IS ALREADY SET (EXACT; OFF: EVERY CALL MADE)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_texskip, have_texskip, 0, 0 },   /* r287 (R2) */
    { "pscskip", "SKIP SAME PS CONSTANTS", "ON: THE DRAW PASSES SKIP PIXEL SHADER CONSTANTS THAT CHANGE NOTHING (EXACT; OFF: EVERY CALL MADE)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_pscskip, have_pscskip, 0, 0 },   /* r287 (R2) */
    { "sortnative", "SORT NATIVE", "ON: THE DRAW LIST SORT AS PLAIN C, ~2.8X FASTER (EXACT; OFF: THE TYPED SORT)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_sortnative, have_sortnative, 0, 0 },   /* r289 (recchain 19) */
    { "sort2a", "SORT NATIVE NIGHT", "ON: SORT NATIVE ALSO TAKES THE DRAW LISTS IT REFUSES AT NIGHT (EXACT, LESS DRAW CORE WORK; NEEDS SORT NATIVE)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_sort2a, have_sort2a, 0, 0 },   /* recchain (12-19): default ON = the initializer (BA318); read at each sort */
    { "sndnat", "SOUND PASS NATIVE", "ON: THE 3D SOUND PASS UPDATES ITS VOICES WITH NATIVE CODE (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_sndnat, have_sndnat, 0, 0 },   /* recchain (12-20): default ON since R473 (BA325) = the initializer; read at each pass */
    { "posenat", "POSE MATHS NATIVE", "ON: PEOPLE'S POSES ARE WORKED OUT WITH NATIVE CODE (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_posenat, have_posenat, 0, 0 },   /* recchain (12-20): default ON since R473 (BA325) = the initializer; read at each call */
    { "solvnat", "PROP SOLVER NATIVE", "ON: HIT PROPS AND WRECK PIECES ARE SOLVED WITH NATIVE CODE (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_solvnat, have_solvnat, 0, 0 },   /* Physics (12-22, PH-33): read at each call */   /* default ON since R477 (BA353) = the initializer */
    { "boxnat", "PROP PAIRS NATIVE", "ON: WHICH PROPS TOUCH IS WORKED OUT WITH NATIVE CODE (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_boxnat, have_boxnat, 0, 0 },   /* Physics (12-22, PH-33): read at each call; the pair walk and the broad phase need PAIR WALK NATIVE on */   /* default ON since R478 (BA359) = the initializer */
    { "motnat", "PROP MOTION NATIVE", "ON: MOVING PROPS ARE STEPPED WITH NATIVE CODE (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_motnat, have_motnat, 0, 0 },   /* Physics (12-22, PH-33): read at each call */   /* default ON since R478 (BA359) = the initializer */
    { "sprnat", "SPRITES NATIVE", "ON: THE SKY'S, THE EFFECTS' AND THE LAMP FLARES' SPRITES ARE BUILT WITH NATIVE CODE (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_sprnat, have_sprnat, 0, 0 },   /* recchain (12-21): default ON since R474 (BA335) = the initializer; read at each call */
    { "cullall", "CULL ALL NATIVE", "ON: ONE OBJECT'S WHOLE VISIBILITY TEST AND ITS SHADOW BOX RUN AS ONE NATIVE FUNCTION (EXACT, LESS CORE 0 WORK; CULL NATIVE 1 THEN DOES NOTHING)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_cullall, have_cullall, 0, 0 },   /* recchain (12-22): read at each call */   /* default ON since R475 (BA344) = the initializer */
    { "pathnat", "PATH SEARCH NATIVE", "ON: THE COPS' SEARCH FOR A WAY OVER THE ROAD MAP RUNS AS NATIVE CODE (EXACT, LESS CORE 0 WORK IN CHASES AND CRASHES)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_pathnat, have_pathnat, 0, 0 },   /* recchain (12-22): read at each call */   /* default ON since R477 (BA353) = the initializer */
    { "ringclr", "RING CLEAR NATIVE", "ON: WHEN A HIT STARTS PARTICLES, THEIR EMPTY PLACES ARE COPIED, NOT BUILT ONE BY ONE (EXACT, LESS CORE 0 WORK IN CRASHES)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_ringclr, have_ringclr, 0, 0 },   /* recchain (12-22): read at each call */   /* default ON since R477 (BA353) = the initializer */
    { "fxglow", "LIGHT GLOWS NATIVE", "ON: THE GLOWS OF STREET LIGHTS AND SIGNALS ARE MADE WITH NATIVE CODE (EXACT, LESS CORE 0 WORK AT NIGHT)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_fxglow, have_fxglow, 0, 0 },   /* recchain (12-23): default on = the initializer; read at each call */
    { "raynat", "RAY WALK NATIVE", "ON: THE EFFECTS' GROUND HEIGHT RAY RUNS AS ONE NATIVE FUNCTION (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_raynat, have_raynat, 0, 0 },   /* material (12-22, MA-38): read at each ray */   /* default ON since R475 (BA344) = the initializer */
    { "vehnative", "VEH NATIVE", "ON: THE VEHICLE PART WALK AS PLAIN C (EXACT)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_vehnative, have_vehnative, 0, 0 },   /* r289 (physics P2) */
    { "raddnative", "RECORD NATIVE", "ON: THE BATCH CULL'S RECORD ADDS AS PLAIN C (EXACT; OFF: THE TYPED FLUSH)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_raddnative, have_raddnative, 0, 0 },   /* r297 (recchain 20) */
    { "raddcomp", "RECORD COMPONENTS", "WITH RECORD NATIVE: THE CLONE COMPONENTS AND NEAR RECORDS BUILT NATIVELY TOO (EXACT; OFF: THEY ABORT TO THE TYPED FLUSH)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_raddcomp, have_raddcomp, 0, 0 },   /* r313 (recchain radd fix4) */
    { "night4000", "NIGHT RECORDS NATIVE", "AT NIGHT (NO-SHADOW MODE) THE CARS' COMPONENT 4000H BUILT NATIVELY. JOB ONLY: IN THE VEHICLE JOB (OFF CORE 0); + SERIAL: ON CORE 0 TOO (SLOWER THERE). EXACT",
      PG_NAT, K_CHOICE, 0, 2, 1, 1, k_night4000_l, ap_night4000, have_night4000, 0, 0 },   /* P2 (11-21; r3 11-25): 0x25BFB0; default 0 OFF (R458, E7 night A/B: JOB ONLY lost ~0.7 fps on core 1) = dpl_radd_night4000's initializer 0 */
    { "partk", "PART CHECKS FAST", "THE VEHICLE JOB'S RECORD BUILDS CHECK THEIR PRIVATE BYTES BY RANGES AND WORDS, NOT BYTE BY BYTE (EXACT; LESS CPU ON CORES 1 AND 3)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_partk, have_partk, 0, 0 },   /* recchain B4 K1-K3 (11-26): default 0 = dpl_radd_partk's initializer; read once a job */
    { "boundsdrop", "BOUNDS DROP", "ON: THE RENDER THREAD (CORE 1) SKIPS DRAWS WHOSE VERTEX BOX IS WHOLLY OFF SCREEN OR BEHIND THE EYE (EXACT). COUNT: TESTED AND COUNTED, ALL DRAWN (TEST)",
      PG_DBG, K_CHOICE, 0, 2, 1, 1, k_bdrop_l, ap_boundsdrop, have_boundsdrop, 0, 0, 0, NULL },   /* gxm51 (R455, 11-22): option C; default 1 = dpl_bounds_drop's initializer; SAVED */
    { "bdwdtime", "WOULD-DROP TIME", "ON (WITH BOUNDS DROP COUNT): TIMES THE DRAWS BOUNDS DROP WOULD SKIP ON THE RENDER THREAD (CORE 1), IN THE LOG (TEST)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_bdwdtime, have_bdwdtime, 0, 0, 0, NULL },   /* GPU backend (12-16): gxm85; saved; default OFF = the initializer */
    { "bdrefbox", "REFERENCED BOX", "ON (WITH BOUNDS DROP ON): ALSO SKIPS DRAWS WHOSE USED VERTICES ARE WHOLLY OFF SCREEN (EXACT). COUNT: COUNTED ONLY (TEST)",
      PG_DBG, K_CHOICE, 0, 2, 1, 1, k_bdrop_l, ap_bdrefbox, always, 0, 0, 0, NULL },   /* GPU backend (12-16): gxm89; saved; default OFF = the initializer */
    { "icall", "CALL CACHE", "ON: THE GAME'S INDIRECT CALLS REMEMBER THEIR LAST TARGET (EXACT; OFF: EVERY CALL LOOKED UP)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_icall, have_icall, 0, 0 },   /* r299 */
    { "fastcopy", "FAST COPIES", "ON: THE GAME'S FIXED-SIZE MEMORY COPIES RUN IN PLACE, NOT THROUGH THE COPY HELPER (EXACT; TEST)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_fastcopy, always, 0, 0 },   /* coordinator (12-16): E4, ADD96 BA166; saved; default 0 = the initializer */
    { "rowcache", "CALL ROW CACHE", "ON: THE GAME'S CALLS BY ADDRESS ALSO REMEMBER THEIR ROWS (EXACT; OFF: A ROW LOOKED UP AT EVERY CALL)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_rowcache, have_rowcache, 0, 0 },   /* R431: runtime batch A1 */
    { "physdv", "PHYS DEVIRT", "ON: THE PHYSICS CODE'S HOT INDIRECT CALLS GO STRAIGHT TO THEIR ROWS (EXACT; OFF: THROUGH THE CALL LOOKUP)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_physdv, have_physdv, 0, 0 },   /* r313 (physics_dv) */
    { "querydv", "QUERY DEVIRT", "ON: THE WORLD QUERY'S CELL WALK CALLS ITS HIT TEST STRAIGHT (EXACT; OFF: THROUGH THE CALL LOOKUP)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_querydv, have_querydv, 0, 0 },   /* r316 (material qdv) */
    { "skytyped", "SKY TYPED", "ON: THE SKY / TIME-OF-DAY UPDATE RUNS AS TYPED C (EXACT; OFF: THE GAME'S CODE AS LIFTED)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_skytyped, have_skytyped, 0, 0 },   /* P2 (10-30): sky rows */
    { "skytime", "SKY TYPED TIMING", "ON: THE SKY UPDATE'S MS A FRAME IN THE LOG EVERY 5 S (WITH SKY TYPED ON OR OFF)",
      PG_NAT, K_BOOL, 0, 1, 1, 0, NULL, ap_skytime, have_skytime, 0, 0 },   /* P2 (10-30): sky rows' timers */
    { "carvtyped", "CAR VISUAL TYPED", "ON: THE CARS' VISUAL UPDATE (0x21ADA0 AND ITS PARTS) RUNS AS TYPED C (EXACT; OFF: THE GAME'S CODE)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_carvtyped, have_carvtyped, 0, 0 },   /* M4 (10-30): the car visual row (default OFF) */
    { "carvtime", "CAR VISUAL TIMING", "ON: THE CARS' VISUAL UPDATE MS A FRAME IN THE LOG EVERY 5 S (WITH CAR VISUAL TYPED ON OR OFF)",
      PG_NAT, K_BOOL, 0, 1, 1, 0, NULL, ap_carvtime, have_carvtime, 0, 0 },   /* M4 (10-30): the car visual row's timers */
    { "rgfp", "DRAW CORE FLOATS", "ON: THE DRAW CORE COMPUTES FLOATS AS THE GAME THREAD DOES (DENORMALS KEPT); OFF: THE VITA'S FAST MODE",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_rgfp, have_rgfp, 0, 0 },   /* r300 */
    { "matdefer", "MATRICES ON RENDER THREAD", "ON: THE DRAW CORE HANDS EACH DRAW'S MATRIX PRODUCT TO THE RENDER THREAD, WHICH COMPUTES IT IN THE DRAW CORE'S FLOAT MODE (SAME PICTURE); OFF: THE DRAW CORE COMPUTES IT",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_matdefer, have_matdefer, 0, 0, 0, NULL },   /* R450 (port, 11-17): N14; default 0 = dpl_matdefer's initializer; UNSAVED; held at 0, grey, while vscdelta 0 or DRAW MERGE on */
    { "vcdigest", "VERTEX CONSTANT DIGEST", "ON: THE RENDER THREAD LOGS A DIGEST OF THE SHADER CONSTANTS IT UPLOADS, EVERY 150 FRAMES (A TEST FOR MATRICES ON RENDER THREAD; COSTS THE RENDER THREAD TIME)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_vcdigest, have_vcdigest, 0, 0, 0, NULL },   /* R450 (port, 11-17): the GPU's dpl_vc_digest (default 0); UNSAVED; hidden until the symbol exists */
    { "sortregion", "SORT ON DRAW CORE", "ON: THE DRAW LIST SORT RUNS ON THE DRAW CORE, OFF THE GAME THREAD (EXACT; ON BY DEFAULT)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_sortregion, have_sortregion, 0, 0 },   /* M4 sort package; PO-5e (ideas 11-29, coordinator Q5 / Q6 11-30): default 1 = dpl_offload_sort_region's Vita initializer 1u (the decomp half, same build; the XH_HARNESS build keeps 0u) */
    { "entitypar", "ENTITY PAR", "ON: THE TICK'S ENTITY / PHYSICS LOOP SPLIT OVER CORES 0, 3 AND 1 (EXACT; A TEST, OFF BY DEFAULT)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_entitypar, have_entitypar, 0, 0 },   /* r304 (material) */
    { "agentspar", "AGENTS PAR", "ON: THE TRAFFIC AGENTS' WALK SPLIT OVER CORES 0, 3 AND 1 (EXACT; A TEST, OFF BY DEFAULT)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_agentspar, have_agentspar, 0, 0 },   /* r301 (physics) */
    { "vehpar", "VEH PAR", "ON: THE LISTED CARS' UPDATES SPLIT OVER CORES 3, 1 AND 0 (EXACT; A TEST, OFF BY DEFAULT)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_vehpar, have_vehpar, 0, 0 },   /* r301 (recchain 22) */
    { "vehparjobs", "VEH PAR JOBS", "WITH VEH PAR: THE CARS' FLUSHES (AND DRAWS) CULLED AND RECORDED ON THE PARTS TOO",
      PG_DBG, K_CHOICE, 0, 2, 1, 0, k_vehparjobs_l, ap_vehparjobs, have_vehparjobs, 0, 0 },   /* r301 (recchain 23) */
    { "commitview", "COMMIT VIEW", "ON: THE DRAW CORE'S EFFECT COMMITS READ THEIR CONSTANTS IN PLACE (EXACT; A TEST)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_commitview, have_commitview, 0, 0 },   /* r301 (material R3) */
    { "vscstore", "VSC DIRECT STORE", "ON: THE DRAW CORE'S EFFECT COMMITS STORE CHANGED SHADER CONSTANTS DIRECTLY (EXACT). VERIFY: MADE AS BEFORE, PREDICTED AND COMPARED (TEST)",
      PG_NAT, K_CHOICE, 0, 2, 1, 1, k_vscstore_l, ap_vscstore, have_vscstore, 0, 0, 1, NULL },   /* R456 (11-22); SAVED */
    { "blockfast", "BLOCK FAST", "ON: THE DRAW CORE'S STATE BLOCKS APPLIED ON A FASTER PATH (EXACT; A TEST)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_blockfast, have_blockfast, 0, 0 },   /* r301 (material cut 2) */
    { "paramsfused", "PARAMS FUSED", "ON: THE DRAW CORE'S PARAMETER DRAWS CALL THEIR KNOWN SETTERS DIRECTLY (EXACT; ON BY DEFAULT SINCE R415)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_paramsfused, have_paramsfused, 0, 0 },   /* r305 (material cut 1a); default 1 in R415 (R413 t4 A/B) */
    { "setupfast", "SETUP FAST", "ON: A DRAW LEAVES OUT SET-UP WORK THAT WOULD CHANGE NOTHING (EXACT, LESS DRAW CORE WORK); VERIFY: CHECKS IT, SLOWER",
      PG_NAT, K_CHOICE, 0, 2, 1, 1, k_setupfast_l, ap_setupfast, have_setupfast, 0, 0, 0, NULL },   /* material (12-14, MA-21): default 1 = the initializer; read at each draw; since 12-15 */
    { "memrows", "MEMBER ROWS", "ON: A REPEATED DRAW'S CONSTANTS ARE MADE IN ONE PIECE (SAME PICTURE, LESS DRAW CORE WORK); VERIFY: CHECKS IT, SLOWER",
      PG_NAT, K_CHOICE, 0, 2, 1, 1, k_memrows_l, ap_memrows, have_memrows, 0, 0, 0, NULL },   /* material (12-14, MA-22): default 1 = the initializer; read once a run; since 12-15 */
    { "mrproj", "NIGHT MEMBER ROWS", "ON: MEMBER ROWS ALSO SERVES THE CITY AT NIGHT (SAME PICTURE, LESS DRAW CORE WORK; NEEDS MEMBER ROWS)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_mrproj, have_mrproj, 0, 0 },   /* material (12-19, MA-37): default ON = the initializer (BA318); read once a run */
    { "mrinst", "INSTANCE MEMBER ROWS", "ON: MEMBER ROWS ALSO SERVES COLOURED OBJECTS (SAME PICTURE, LESS DRAW CORE WORK; NEEDS MEMBER ROWS)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_mrinst, have_mrinst, 0, 0 },   /* material (12-22, MA-39): default ON = the initializer (BA364); read at each run and draw */
    { "matswitch", "MATERIAL SWITCH NATIVE", "ON: CHANGING THE MATERIAL BETWEEN DRAWS RUNS NATIVE CODE (SAME PICTURE, LESS DRAW CORE WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_matswitch, have_matswitch, 0, 0 },   /* material (12-22, MA-41): default ON = the initializer (BA374); read at each call */
    { "piecefirst", "PIECES TEST FIRST", "ON: A SMASHED PROP'S PIECES ARE TESTED AGAINST THE VIEW BEFORE THEIR DRAW WORK (EXACT; CORE 0)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_piecefirst, have_piecefirst, 0, 0 },   /* material (11-11): 0x19E500; default ON 11-12 (R436 A/B neutral, core 0 work off) */
    { "boxreject", "BOX REJECT", "ON: THE WORLD STEP'S BOX TESTS SKIP PAIRS A FACE TEST SEPARATES (EXACT; CORE 0; INERT WITH PHYSICS ONE TICK LATE ON)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_boxreject, have_boxreject, 0, 0 },   /* P2 (11-12): 0x18450's sub-box calls; default ON since 11-13 (R440 prologue A/B) */
    { "boxskip", "BOX SKIP CALLS", "WITH BOX REJECT ON: A SEPARATED PAIR'S BOX TEST CALL IS NOT MADE AT ALL (EXACT; CORE 0)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_boxskip, have_boxskip, 0, 0 },   /* P2 (11-14): REJECT SKIPS THE CALL; default ON since 11-16 (R444: exact, crossing -1.95 ms) */
    { "sweeptyped", "WHEEL RAYS TYPED", "THE CARS' WHEEL RAY TEST 0x18AF0 IN TYPED C (EXACT; CORE 0)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_sweeptyped, have_sweeptyped, 0, 0 },   /* P2 (11-15): the row DplSweep18AF0; OFF = its verbatim copy */
    { "m6ground", "GROUND AHEAD", "THE PHYSICS STEP'S GROUND QUERIES MADE AHEAD ON CORE 1 (EXACT; INLINE = A CHECK ON CORE 0)",
      PG_DBG, K_CHOICE, 0, 2, 1, 0, k_m6ground_l, ap_m6ground, have_m6, 0, 0 },   /* r309 (M6) */
    { "m6verify", "M6 VERIFY", "ON: EVERY REPLAYED GROUND QUERY ALSO CHECKED AGAINST THE REAL ONE (A TEST; SLOWER)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_m6verify, have_m6, 0, 0 },   /* r309 (M6) */
    { "m6s1at", "M6 START", "WHERE THE AHEAD STAGE STARTS IN EACH PHYSICS SUBSTEP",
      PG_DBG, K_CHOICE, 0, 1, 1, 0, k_m6s1_l, ap_m6s1, have_m6, 0, 0 },   /* r309 (M6) */
    { "m6pure", "M6 PURE", "ON: THE AHEAD STAGE'S RESULTS CHECKED FOR READS OF THE CALLER'S STACK (EXACT; A TEST)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_m6pure, have_m6pure, 0, 0 },   /* r313 (M6 v2) */
    { "m6step", "M6 ONE WAKE", "ON: ONE AHEAD JOB A PHYSICS STEP (ONLY ITS FIRST SUBSTEP WAITS FOR THE WAKE); OFF: ONE A SUBSTEP",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_m6step, have_m6v3, 0, 0 },   /* M6 v3 */
    { "m6worker", "M6 WORKER", "THE CORE THE GROUND AHEAD STAGE RUNS ON (W2: THE INLINE LAYOUT ONLY)",
      PG_DBG, K_CHOICE, 0, 2, 1, 1, k_m6worker_l, ap_m6worker, have_m6v3, 0, 0 },   /* M6 v3 */
    { "f4sky", "SKY JOB", "ON: THE SKY IS RECORDED ON A WORKER BESIDE THE OCCLUSION PASS (EXACT)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_f4sky, have_f4sky, 0, 0 },   /* r313 (M4 F4a); r389: default ON (r334 device keeper, the user) */
    { "f4worker", "SKY JOB WORKER", "THE WORKER THAT RUNS THE SKY JOB (0: CORE 3, 1: CORE 1, 2: CORE 2 IN THE INLINE BUILD)",
      PG_DBG, K_CHOICE, 0, 2, 1, 1, k_f4worker_l, ap_f4worker, have_f4sky, 0, 0 },   /* r313 (M4 F4a); r389: default worker 1 */
    { "m7lag", "AI ONE TICK LATE (NOT EXACT)", "ON: THE TRAFFIC AI RUNS ON ITS OWN CORE, ITS RESULTS ONE TICK (1/120 S) LATE (NOT EXACT)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_m7lag, have_m7, 0, 0 },   /* r311 (M7 option 2 v2) */
    { "m7core", "AI CORE", "THE CORE THE TRAFFIC AI RUNS ON WITH AI ONE TICK LATE",
      PG_DBG, K_CHOICE, 0, 2, 1, 0, k_m7core_l, ap_m7core, have_m7, 0, 0 },   /* r311 (M7); v3.4: core 2 */
    { "m7learn", "AI SNAP LEARN", "ON: THE AI LEARNS WHICH PAGES THE GAME CHANGES UNDER IT AND COPIES THEM AT EACH START",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_m7learn, have_m7, 0, 0 },   /* r311 (M7) */
    { "m7early", "AI FORK EARLY (NOT EXACT)", "ON (WITH AI ONE TICK LATE): THE AI JOB STARTS AT THE TICK'S START, NOT AT THE TRAFFIC SLOT (A LONGER WINDOW; INPUTS A PART-TICK OLDER)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_m7early, have_m7early, 0, 0 },   /* M7 v3.3 */
    { "m7timers", "AI TIMERS", "ON: THE AI JOB'S TIME SPLIT (SLOW PATH, PAGE COPIES, DIFF, THE CODE) IN THE [m7] LINE",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_m7timers, have_m7early, 0, 0 },   /* M7 v3.3 */
    { "m7keep", "AI KEEP MAPS", "ON: THE AI KEEPS ITS READ MAPPINGS OF THE GAME'S PAGES FROM ONE JOB TO THE NEXT (OFF: MAPPED AGAIN EVERY JOB, AS V3.3)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_m7keep, have_m7v34, 0, 0 },   /* M7 v3.4 */
    { "m7quiet", "AI SNAP QUIET (NOT EXACT)", "ON: PAGES THE GAME STOPPED CHANGING LEAVE THE AI'S SNAPSHOT SET (FEWER PAGE COPIES AT THE FORK; THE AI READS THEM LIVE)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_m7quiet, have_m7v34, 0, 0 },   /* M7 v3.4 */
    { "jobspin", "JOB JOIN SPIN", "HOW LONG THE GAME THREAD SPINS AT A JOB'S JOIN BEFORE IT SLEEPS (OFF: SLEEPS AT ONCE, AS BEFORE; A JOB ENDING IN THE SPIN SKIPS THE KERNEL'S WAKE)",
      PG_DBG, K_CHOICE, 0, 3, 1, 0, k_jobspin_l, ap_jobspin, have_jobs, 0, 0 },   /* r338 */
    { "gospin", "JOB WORKER SPIN", "HOW LONG A WORKER SPINS FOR ITS NEXT JOB BEFORE IT SLEEPS (BURSTS OF PARTS START AT ONCE; IT HOLDS ITS CORE MEANWHILE)",
      PG_DBG, K_CHOICE, 0, 3, 1, 0, k_gospin_l, ap_gospin, have_jobs, 0, 0 },   /* r338 */
    { "wprio", "WORKERS PRIORITY", "THE JOB WORKERS' THREAD PRIORITY (LOWER = FIRST ON A SHARED CORE; THE RENDER THREAD AND REGION ARE AT 0)",
      PG_DBG, K_CHOICE, 0, 5, 1, 2, k_jobprio_l, ap_wprio, have_jobs, 0, 0 },   /* r338 */
    { "aiprio", "AI THREAD PRIORITY", "THE AI ONE TICK LATE THREAD'S PRIORITY (CORE 3 IS SHARED WITH THE MUSIC AT -10 AND THE SYSTEM)",
      PG_DBG, K_CHOICE, 0, 5, 1, 2, k_jobprio_l, ap_aiprio, have_jobs, 0, 0 },   /* r338 */
    { "rgprio", "REGION PRIORITY", "THE DRAW PASSES' THREAD PRIORITY (CORE 2; THE GAME WAITS FOR IT AT EACH FRAME'S START)",
      PG_DBG, K_CHOICE, 0, 5, 1, 4, k_jobprio_l, ap_rgprio, have_jobs, 0, 0 },   /* r338 */
    { "mixcore", "MIXER CORE", "THE AUDIO MIXER'S CORE. 2 SHARES THE DRAW CORE (IT PREEMPTS THE DRAW PASSES). PICK THE CORE WITHOUT THE VEHICLE JOB",
      PG_DBG, K_CHOICE, 0, 2, 1, 1, k_mixcore_l, ap_mixcore, have_mixcore, 0, 0 },   /* r413 (port); R414: default 1 = core 1 (R413 t1 + t4; the job's default is core 3) = dpl_mix_core's initializer 1 */
    { "dqpin", "DISPLAY QUEUE CORE", "WHERE THE THREAD THAT FLIPS THE FRAME RUNS. OFF: GXM'S OWN (CORE 0, THE GAME'S). SAME PICTURE",
      PG_DBG, K_CHOICE, 0, 2, 1, 2, k_dqpin_l, ap_dqpin, have_dqpin, 0, 0, 0, NULL },   /* PO-5c gxm56 rev 2 (ideas_1129 dq-pin-off-core0): default 0 = xgl_dq_pin's initializer 0; saved */
    { "audiolw", "AUDIO LOCK LW", "ON: LIGHT AUDIO LOCK. THE MIXER LETS A WAITING GAME THREAD IN BETWEEN VOICES, NOT AFTER THE WHOLE GRAIN. AT ONCE (OFF AT EVERY BOOT)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_audiolw, have_audiolw, 0, 0, 0, NULL },   /* A9 (port, 11-17): default 0 = dpl_audio_lw's initializer; not saved (A9 v2) */
    { "fastmix", "FAST AUDIO MIX", "ON: THE AUDIO MIXER'S CHEAPER LOOPS, THE SAME SOUND BIT FOR BIT. THE MIXER RUNS ON THE MIXER CORE, SO IT FREES RENDER TIME THERE. EXACT (ON AT EVERY BOOT)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_fastmix, have_fastmix, 0, 0, 0, NULL },   /* R457: default 1 = the initializer */
    { "drawnoclk", "D3D DRAW NO CLOCK", "ON: THE DRAW CALLS SKIP THEIR TWO CLOCK READS (A TIMER NOTHING ON THE VITA READS). EXACT",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_drawnoclk, have_drawnoclk, 0, 0 },   /* r413 (port); R414: default on (device A/B R413 t1), = xd3d_draw_noclock's initializer */
    { "fastpages", "FAST PAGE COPIES", "ON: THE JOBS' 4 KB PAGE COPIES AND COMPARES (SNAPSHOTS, MERGES) USE NEON (JOB BENCH CHECKS AND TIMES BOTH)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_fastpages, have_jobs, 0, 0 },   /* r338 */
    { "freezetest", "FREEZE TEST (RUN ONCE)", "THE PICTURE STANDS STILL FOR 25 SECONDS ON PURPOSE WHEN THE MENU CLOSES, THEN GOES ON: THE LOG MUST NAME THE THREAD CHOSEN HERE",
      PG_DBG, K_CHOICE, 0, 2, 1, 0, k_frztest_l, ap_frztest, have_frztest, 0, 0 },   /* port (12-24): an action, not saved */
    { "crashtest", "CRASH TEST (RUN ONCE)", "ON: CRASHES THE GAME ON PURPOSE WHEN THE MENU CLOSES: WANT THE SYSTEM'S ERROR POPUP, THE VITA STILL WORKING, AND UX0:DATA/DPLVITA/CRASH.TXT",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_crashtest, always, 0, 0 },   /* r384 */
    { "jobbench", "JOB BENCH (RUN ONCE)", "ON: TIMES THE PAGE COPY / COMPARE (C LIBRARY VS NEON) AND EACH WORKER'S START + JOIN AT EACH SPIN SETTING, INTO THE LOG",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_jobbench, have_jobs, 0, 0 },   /* r338 */
    { "groupg", "LIGHT SLOTS ON A WORKER (EXACT)", "ON: TEN LIGHT SLOTS OF THE GAME TICK RUN AHEAD ON A WORKER, EACH CHECKED AND KEPT AT ITS OWN SLOT (EXACT)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_groupg, have_groupg, 0, 0 },   /* r331 (recchain tick2w v3) */
    { "groupgw", "LIGHT SLOTS WORKER", "THE WORKER THE LIGHT SLOTS RUN ON (AUTO: WORKER 0, CORE 3; WORKER 1, CORE 1 IN THE INLINE BUILD)",
      PG_DBG, K_CHOICE, 0, 3, 1, 0, k_t2worker_l, ap_groupgw, have_groupg, 0, 0 },   /* r331 (recchain tick2w v3) */
    { "physlag", "PHYSICS ONE TICK LATE (NOT EXACT)", "THE ENTITY LOOP AND THE WORLD STEP AS ONE JOB ON A WORKER, THEIR RESULTS ONE TICK (1/120 S) LATE (NOT EXACT)",
      PG_DBG, K_CHOICE, 0, 4, 1, 0, k_physlag_l, ap_physlag, have_physlag, 0, 0 },   /* r331 (recchain tick2w v3; v4: (c)) */
    { "physlagw", "PHYSICS JOB WORKER", "THE WORKER THE PHYSICS JOB RUNS ON (AUTO: WORKER 1, CORE 1; WORKER 2, CORE 2 IN THE INLINE BUILD; NOT THE LIGHT SLOTS' WORKER)",
      PG_DBG, K_CHOICE, 0, 3, 1, 0, k_t2worker_l, ap_physlagw, have_physlag, 0, 0 },   /* r331 (recchain tick2w v3) */
    { "rebasert", "REBASE ON CORE 2", "ON: THE DRAW RECORDS' REBASE RUNS ON THE DRAW CORE, NOT CORE 0 (EXACT; OWN-CORE DRAW PASSES ONLY)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_rebasert, have_rebasert, 0, 0 },   /* r311 (coordinator); r312 default ON (device 10-24: core 0 -2.9 ms) */
    { "rbfast", "REBASE FAST", "FAST: THE RECORDS' REBASE TESTS 8 WORDS AT A TIME, WITH PREFETCH (EXACT; A TEST)",
      PG_DBG, K_CHOICE, 0, 1, 1, 1, k_rbfast_l, ap_rbfast, have_rbfast, 0, 0 },   /* M4 B1 (11-11); default FAST 11-12 (R436 A/B: region -2.4..-2.7 ms) */
    { "holeskip", "REBASE HOLE SKIP", "ON: THE REBASE SKIPS THE ARENA HOLES THE VEHICLE JOB'S PLACE AHEAD LEAVES (EXACT; A TEST)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_holeskip, have_holeskip, 0, 0, 0, NULL },   /* P2 (11-17): default OFF = dpl_offload_hole_skip's initializer 0 */
    { "sortearly", "SORT EARLY", "ON: THE DRAW LIST IS SORTED ON THE DRAW CORE WHILE THE GAME THREAD PREPARES THE HAND-OFF; NEEDS SORT ON DRAW CORE (EXACT; A TEST)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_sortearly, have_sortearly, 0, 0, 0, NULL },   /* M4-14 (12-14): default ON = the initializer; read at each hand-off, mode FRAME AND TICKS only; since 12-15 */
    { "rblist", "REBASE BY LIST", "ON: THE DRAW CORE FIXES THE VIEW POINTERS OF THE LISTED RECORDS ONLY, NO SCAN; NEEDS REBASE ON CORE 2 (A TEST)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_rblist, have_rblist, 0, 0, 0, NULL },   /* M4-14 (12-14): default ON = the initializer; read at each prepare; since 12-15 */
    { "copyearly", "EARLY COPY", "ON: THE DRAW CORE COPIES MOST OF THE DRAW RECORDS BEFORE THE HAND-OFF (EXACT; A TEST). VERIFY: THE COPY IS COMPARED FIRST (SLOWER)",
      PG_DBG, K_CHOICE, 0, 2, 1, 1, k_copyearly_l, ap_copyearly, have_copyearly, 0, 0, 0, NULL },   /* M4-14 part 3 (12-14): default 1 = the initializer; read at each frame start, mode FRAME AND TICKS only; since 12-15 */
    { "shasync", "ASYNC SHADER COMPILES", "ON: A SHADER NOT YET COMPILED IS COMPILED ON CORE 3 AND ITS DRAWS SKIPPED UNTIL THEN (NO STALL); OFF: THE FRAME WAITS FOR IT",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_shasync, have_shasync, 0, 0 },   /* r336 (port: Halo CE Vita's async shaders) */
    { "vehjob", "VEHICLES OWN CORE (NOT EXACT)", "ON: THE CARS' UPDATES AS ONE JOB ON CORE 3, THEIR DRAW RECORDS PLACED AFTER THE OTHERS (NOT EXACT)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_vehjob, have_vehjob, 0, 0 },   /* r312 (physics F1) */
    { "vehjobdraws", "VEHICLE JOB DRAWS", "WITH VEHICLES OWN CORE: THE CARS' DRAW JOBS RUN ON THE JOB TOO",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_vehjobdraws, have_vehjobdraws, 0, 0 },   /* r312 (physics F1) */
    { "vehjobts", "VEHICLE JOB TIMING", "ON: THE VEHICLE JOB'S JOIN TIMED BY PART (PLACEMENTS / FOR REAL) IN THE [veh job] PHASES LINE (TWO CLOCK READS A JOB)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_vehjobts, have_vehjobts, 0, 0 },   /* r340 (physics F1 v4) */
    { "vehjobw", "VEHICLE JOB WORKER", "WITH VEHICLES OWN CORE: THE WORKER THE JOB RUNS ON (THE HELPER PARTS TAKE THE OTHERS)",
      PG_DBG, K_CHOICE, 0, 1, 1, 0, k_vehjobw_l, ap_vehjobw, have_vehjobw, 0, 0 },   /* r341 (physics F1 worker A/B) */
    { "vjparts", "VEHICLE JOB PARTS", "WITH VEHICLES OWN CORE: 1 THE JOB ALONE; 2 / 3 ALSO HELPERS ON MORE WORKERS (FEWER WHEN THEY ARE BUSY)",
      PG_DBG, K_INT, 1, 3, 1, 2, NULL, ap_vjparts, have_vjparts, 0, 0 },   /* r331 (physics F1 parts) */
    { "vjfsplit", "VEHICLE JOB SPLIT FLUSHES", "WITH VEHICLE JOB PARTS 2 / 3: A FLUSH'S RECORDS BUILT IN TWO HALVES ON TWO PARTS (THE SAME RECORDS)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_vjfsplit, have_vjfsplit, 0, 0 },   /* recchain (10-29): F1 split flushes */
    { "vjwalks", "VEHICLE JOB SPLIT WALKS", "WITH VEHICLE JOB PARTS 2 / 3: THE CARS' WALKS ON THE JOB AND ITS HELPERS (THE SAME RESULT)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_vjwalks, have_vjwalks, 0, 0 },   /* P2 (10-29): F1 split walks */
    { "vjbal", "VEHICLE JOB BALANCE", "ON: THE JOB'S PARTS SHARE THE WORK BY EACH CORE'S MEASURED SPEED (THE SAME RESULT; OFF: EQUAL SHARES)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_vjbal, have_vjbal, 0, 0 },   /* P2 (10-30): F1 balance (default on) */
    { "vjc1", "VEHICLE JOB CORE-1 SHARE", "WITH BALANCE ON: CORE 1'S PART OF THE JOB'S BUILDS, AS A PER CENT OF ITS MEASURED SPEED (LESS: MORE ON CORE 3, MORE: MORE ON CORE 1; THE SAME RESULT; 100: AS BEFORE)",
      PG_DBG, K_INT, 25, 150, 25, 25, NULL, ap_vjc1, have_vjc1, 0, 0, 0, NULL },   /* P2 (11-26): B1 CORE-1 SHARE; default 25 (BA155, R469; was 100) = dpl_vehjob_c1share's initializer */
    { "vjsteal", "VEHICLE JOB JOIN STEAL", "ON: AT THE JOIN CORE 0 BUILDS THE JOB'S LAST UNSTARTED PIECES INSTEAD OF WAITING, ONLY THOSE IT CAN FINISH IN TIME (THE SAME RESULT)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_vjsteal, have_vjsteal, 0, 0, 0, NULL },   /* P2 (11-26): B1 JOIN STEAL; default 0 = dpl_vehjob_jsteal's initializer */
    { "vjhsteal", "VEHICLE JOB HELPER STEAL", "ON: A JOB PART THAT ENDS EARLY TAKES THE OTHER PART'S LAST UNSTARTED PIECES (MORE WORK ON CORE 1; THE SAME RESULT)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_vjhsteal, have_vjhsteal, 0, 0, 0, NULL },   /* P2 (11-26): B1 HELPER STEAL; default 0 = dpl_vehjob_hsteal's initializer */
    { "vjgs", "VEHICLE JOB GUARD SITES", "ON: THE LOG NAMES WHICH GAME CALLS MADE CORE 0 WAIT FOR OR JOIN THE VEHICLE JOB EARLY, AND FOR HOW LONG (A PRINT ONLY; THE SAME RESULT)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_vjgs, have_vjgs, 0, 0, 0, NULL },   /* P2 (11-28): A3 GUARD SITES; default 0 = dpl_vehjob_gsites's initializer */
    { "t21lh", "T2.1 LAYOUT HITS", "ON: THE LOG COUNTS HOW OFTEN THE VEHICLE JOB'S RECORD LAYOUT REPEATS LAST FRAME'S (A PRINT ONLY; THE SAME RESULT)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_t21lh, have_t21lh, 0, 0, 0, NULL },   /* P2 (11-30): T2.1 LAYOUT HITS; default 0 = dpl_t21_lhits's initializer */
    { "lcsplit", "LIGHT CACHE SPLIT", "ON: THE VEHICLE JOB FILLS MISSING LIGHT CELLS OUTSIDE THE LIGHT CACHE LOCK, AND CORE 0'S LIGHT MOVE TAKES THE LOCK (SHORTER WAITS; NO WRONG CELL LIGHTS)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_lcsplit, have_lcsplit, 0, 0, 0, NULL },   /* PH-23 (12-15): LIGHT CACHE SPLIT; default 0 = dpl_vehjob_lcsplit's initializer */
    { "lcpriv", "LIGHT CACHE PRIVATE", "ON: THE VEHICLE JOB LIGHTS ITS CARS FROM ITS OWN COPY OF THE LIGHT CELL CACHE, TAKEN AT EACH FORK (NO LOCK; OVERRIDES LIGHT CACHE SPLIT FOR THE JOB'S ROWS; CORE 0'S SIDE UNCHANGED)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_lcpriv, have_lcpriv, 0, 0, 0, NULL },   /* PH-27 (12-16, ADD96 BA112): LIGHT CACHE PRIVATE; default 0 = dpl_vehjob_lcpriv's initializer */
    { "nearjob", "NEAR CARS IN THE CAR JOB", "ON: THE NEAR CARS' UPDATE RUNS IN THE VEHICLE JOB, AFTER ITS OWN WORK, ON A COPY; CORE 0 TAKES THE RESULTS AT THE JOIN. NEEDS VEHICLE JOB LATE JOIN. CHECK: BOTH RUN, THE RESULTS ARE COMPARED (SLOWER)",
      PG_DBG, K_CHOICE, 0, 2, 1, 0, k_nearjob_l, ap_nearjob, always, 0, 0, 0, NULL },   /* M4 (12-24, ADD96 BA416): default 0 = dpl_nearjob's initializer */
    { "vjser", "VEHICLE JOB SERIAL ORDER", "ON: THE CARS' RECORDS KEEP THEIR SERIAL-RUN ORDER, SO EQUAL SORT KEYS DRAW AS WITHOUT THE JOB (OFF: AS BEFORE)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_vjser, have_vjser, 0, 0 },   /* P2 (10-30): F1 serial order (default on) */
    { "vjpa", "VEHICLE JOB PLACE AHEAD", "ON: THE PARTS WRITE THE CARS' RECORDS INTO A SPAN AT THE ARENA'S TOP, THE JOIN ONLY ORDERS THEM (OFF: AS BEFORE)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_vjpa, have_vjpa, 0, 0 },   /* P2 (10-30): F1 place ahead (default off) */
    { "vjpw", "PLACE ON WORKER", "WITH PLACE AHEAD: THE PARTS ALSO DO THE RECORDS' COUNTS, COPIES AND SERIALS, THE JOIN ONLY CHECKS AND ORDERS THEM (EXACT; OFF: AS BEFORE)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_vjpw, have_vjpw, 0, 0 },   /* P2 (11-11, A8): default on; taken at the next fork (an A/B ROW candidate) */
    { "vjspan", "VEHICLE JOB SPAN BUILD", "WITH PLACE AHEAD: THE PARTS BUILD THE CARS' RECORDS WHERE THEY STAY, NO PRIVATE COPY (THE SAME RECORDS AT OTHER ADDRESSES; OFF: AS BEFORE)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_vjspan, have_vjspan, 0, 0, 0, NULL },   /* P2 (12-11): default ON = dpl_vehjob_span's initializer; read once at the fork; since 12-14 */
    { "vjhand", "VEHICLE JOB BY HAND", "WITH SPAN BUILD: THE CARS' RECORDS AND THEIR BOX TESTS WITH HAND-WRITTEN CODE (THE SAME RECORDS, LESS WORK ON CORES 1 AND 3)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_vjhand, have_vjhand, 0, 0 },   /* recchain (12-23): default on = the initializer; read once a job */
    { "carhand", "CARS HANDLING SHORT FORM", "ON: THE CARS' DRIVING AND PHYSICS STEPS RUN SHORTER CODE (THE SAME RESULTS, LESS WORK ON CORE 0 IN EVERY GAME TICK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_carhand, have_carhand, 0, 0 },   /* material (12-24): default on = the initializer; read once a tick */
    { "vjlate", "VEHICLE JOB LATE JOIN (NOT EXACT)", "WITH VEHICLES OWN CORE: THE JOB JOINS JUST BEFORE THE NEXT FRAME'S SORT. OFF WHILE AI / PHYSICS ONE TICK LATE, GROUP G OR A PAR ROW ARE ON",
      PG_DBG, K_CHOICE, 0, 3, 1, 1, k_vjlate_l, ap_vjlate, have_vjlate, 0, 0 },   /* P2 (11-05): default off; the draws build on the job in this mode, PLACE AHEAD on unless value 2 */
    { "vjfs", "VEHICLE JOB JOIN AT FRAME START", "WITH LATE JOIN: THE JOB JOINS WHILE CORE 0 WAITS FOR THE DRAW CORE, NOT AFTER IT",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_vjfs, have_vjfs, 0, 0 },   /* P2 (11-07; default on 11-10, R413 +1.1 fps): initializer 1; applied with the late mode only */
    { "vjshop", "VEHICLE JOB IN SHOPS + GARAGE (NOT EXACT)", "WITH LATE JOIN ON: THE VEHICLE JOB ALSO RUNS IN THE SHOP AND THE GARAGE. DO NOT CHANGE THE CAR WITH IT ON. CAR LIGHTING MAY BE WRONG",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_vjshop, have_vjshop, 0, 0 },   /* M4 BA299 (12-18): default 0 = dpl_vehjob_shop's initializer; nothing without vjlate, so nothing under a tickmode */
    { "farrate", "FAR CARS THINK LESS (NOT EXACT)", "ON: TRAFFIC FAR FROM YOU RE-PLANS EVERY 2ND / 3RD TIME (KEEP OFF WITH AI ONE TICK LATE)",
      PG_PERF, K_BOOL, 0, 1, 1, 0, NULL, ap_farrate, have_farrate, 0, 0 },   /* r331 (physics D1) */
    { "pedfar", "FAR PEDS THINK LESS (NOT EXACT)", "PEDESTRIANS BEYOND 100 UNITS UPDATE EVERY 2ND TIME (2+4: EVERY 4TH BEYOND 200) WITH THE TIME STEP SCALED",
      PG_PERF, K_CHOICE, 0, 2, 1, 0, k_pedfar_l, ap_pedfar, have_pedfar, 0, 0 },   /* P2 (10-30): D7 */
    { "pedtyped", "PEDESTRIANS TYPED", "ON: THE PEDESTRIAN UPDATE RUNS AS TYPED C (THE SAME RESULT); FAR PEDS TIMING SHOWS ITS MS A FRAME",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_pedtyped, have_pedtyped, 0, 0 },   /* P2 (10-30): PEDESTRIANS TYPED */   /* r360: default ON (device 10-29) */
    { "pedfart", "FAR PEDS TIMING", "ON: THE PEDESTRIAN UPDATE'S COPY TIMES ITSELF (DPL_PEDF TIMERS; OFF: ONE BRANCH A CALL)",
      PG_NAT, K_BOOL, 0, 1, 1, 0, NULL, ap_pedfart, have_pedfart, 0, 0 },   /* P2 (10-30): D7's copy timers */
    { "litter", "LITTER DENSITY (NOT EXACT)", "LITTER ON THE STREETS DRAWN: FEWER ITEMS (THE SAME ONES EVERY FRAME, SPREAD EVENLY)",
      PG_PERF, K_CHOICE, 0, 3, 1, 2, k_litter_l, ap_litter, have_litter, 0, 0 },   /* material (10-30): LITTER DENSITY */
    { "littert", "LITTER TIMING", "ON: THE LITTER'S MS A FRAME AND ITEMS KEPT / DROPPED IN THE LOG EVERY 5 S",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_littert, have_littert, 0, 0 },   /* material (10-30): its counters */
    { "oncecull", "LITTER VIEW CULL", "ON: LITTER OUTSIDE THE VIEW ADDS NO DRAWS (THE SAME PICTURE; DRAW CORE AND CORE 0 FASTER; TEST)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_oncecull, have_oncecull, 0, 0 },   /* M6 (11-11): LITTER VIEW CULL; default ON 11-12 (R436 A/B: fps +0.59, region -1.97 ms) */
    { "partcull", "PER-PART CAR CULL", "ON: CAR PARTS OUTSIDE THE VIEW (AND THEIR SHADOWS) ADD NO DRAWS (THE SAME PICTURE; CORE 0 AND DRAW CORE; TEST)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_partcull, have_partcull, 0, 0 },   /* M6 (11-15): PER-PART CAR CULL; default 0 until the device A/B */
    { "debris", "DEBRIS DENSITY (NOT EXACT)", "DEBRIS PIECES FROM CRASHES: FEWER SPAWNED (ALSO SHIFTS THE GAME'S SHARED RANDOM NUMBERS AFTER A CRASH)",
      PG_PERF, K_CHOICE, 0, 3, 1, 2, k_litter_l, ap_debris, have_debris, 0, 0 },   /* material (10-30): DEBRIS DENSITY */
    { "debrist", "DEBRIS TIMING", "ON: DEBRIS SPAWNS AND PIECES ASKED / ALLOWED A FRAME IN THE LOG EVERY 5 S",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_debrist, have_debrist, 0, 0 },   /* material (10-30): its counters */
    { "raytyped", "RAY TYPED", "ON: THE DEBRIS PIECES' GROUND RAYS RUN AS TYPED C (EXACT; OFF: THE GAME'S CODE AS LIFTED)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_raytyped, have_raytyped, 0, 0 },   /* material (10-30): RAY TYPED */
    { "bigcache", "BIG READ CACHE", "ON: THE ARCHIVE'S LARGE READS (OVER 32 KB) GO THROUGH A 16 MB BLOCK CACHE (8 MB IF 16 IS REFUSED); THE LOG'S IO LINE EVERY 5 S SHOWS THEM",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_bigcache, have_bigcache, 0, 0 },   /* material (10-30): BIG READ CACHE */
    { "tick60", "60 HZ GAME TICKS (NOT EXACT)", "ON: THE GAME TICKS AT 60 HZ, NOT 120, PHYSICS STILL IN STEPS OF 1/120 S. NOT EXACT. TAKES EFFECT AT THE NEXT START",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_tick60, have_tick60, 0, 0 },   /* recchain (11-04): NOT EXACT when on */
    { "realtime", "REAL-TIME GAME SPEED (NOT EXACT)", "ON: WHEN THE FPS DROPS THE GAME SKIPS FRAMES INSTEAD OF RUNNING SLOWER. GAME TIME KEEPS UP WITH REAL TIME DOWN TO 10 FPS; BELOW THAT IT STILL SLOWS. UP TO ABOUT 2 FPS LOWER AT 15-25 FPS. NEEDS MAX CATCH-UP AT 0.10 S. OFF DURING FIXED DT. NOT EXACT",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_realtime, have_realtime, 0, 0, 0, NULL },   /* R446 (recchain staged_realtime, 11-16): default 0 = the initializer; SAVED */
    { "props0", "PROPS", "NO PROPS: NO BREAKABLE OBJECTS, TREES TOO. KEEP TREES: TREES AND BIG OBJECTS STAY. WHAT THEY HID RETURNS AT THE NEXT AREA LOAD OR RESTART. VANISH WHEN HIT: ALL STAY, ONE YOU BREAK IS GONE. REACT, LIMIT: A FEW BROKEN ONES MOVE, THEN GO. A MISSION'S OWN STAY NORMAL. NOT EXACT",
      PG_PERF, K_CHOICE, 0, 4, 1, 0, k_props0_l, ap_props0, have_props0, 0, 0 },   /* material (11-03): NOT EXACT when on */
    { "props0n", "PROPS LIMIT", "AT REACT, LIMIT ONLY: HOW MANY BROKEN PROPS MAY MOVE AT ONCE. THE OLDEST GOES FIRST",
      PG_PERF, K_INT, 3, 5, 1, 4, NULL, ap_props0n, have_props0r, 0, 0 },   /* material (11-04) */
    { "props0t", "PROPS TIMER", "AT REACT, LIMIT ONLY: SECONDS A BROKEN PROP LASTS BEFORE IT GOES",
      PG_PERF, K_INT, 1, 5, 1, 1, NULL, ap_props0t, have_props0r, 0, 0 },   /* material (11-04) */
    { "nofarcity", "NO DISTANT CITY", "ON: THE FAR CITY IS NOT DRAWN: OPEN VIEWS SHOW AN EMPTY HORIZON, STREETS NOT LOADED YET MAY BE MISSING. NOT EXACT. TAKES EFFECT AT THE NEXT FRAME",
      PG_PERF, K_BOOL, 0, 1, 1, 0, NULL, ap_nofarcity, have_nofarcity, 0, 0 },   /* material (11-03): NOT EXACT when on */
    { "asyncrd", "ASYNC ARCHIVE READS", "ON: THE GAME'S LARGE ARCHIVE READS RUN ON A WORKER, AS THE GAME WAS BUILT FOR: LESS STALL, DATA ARRIVES A LITTLE LATER (OFF WHILE A JOB ROW IS ON)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_asyncrd, have_asyncrd, 0, 0 },   /* material (11-02); r393: default on (the user, 11-03; device r392) */
    { "arena1mb", "ARENA IN 1 MB BLOCKS", "ON: AT THE NEXT BOOT GUEST RAM IS 1 MB KUBRIDGE BLOCKS, NOT GPU-MAPPED, SO WRITE WATCH AND IMAGE GUARD WORK. DEBUG ONLY: TIMINGS NOT COMPARABLE (NEEDS KUBRIDGE)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_arena1mb, have_arena1mb, 0, 0 },   /* m3 (11-02) */
    { "mmuwatch", "WRITE WATCH", "ON: STORES INTO RTRIG.TXT'S WATCH=ADDR,LEN[,N] RANGES ARE LOGGED WITH THEIR WRITER (NEEDS KUBRIDGE)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_mmuwatch, have_mmuwatch, 0, 0 },   /* material (10-30): K5a */
    { "mmuimage", "IMAGE GUARD", "ON: ANY STORE INTO THE GAME IMAGE'S READ-ONLY SECTIONS IS LOGGED WITH ITS WRITER (NEEDS KUBRIDGE)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_mmuimage, have_mmuwatch, 0, 0 },   /* material (10-30): K5b */
    { "mmustack", "STACK LOW WATER", "ON: EVERY 5 S EACH PORT THREAD'S FREE STACK IN THE LOG, LOW UNDER 16 KB",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_mmustack, have_mmuwatch, 0, 0 },   /* material (10-30): K5c */
    { "thrinfo", "THREAD DETAIL", "ON: EVERY 5 S EACH THREAD'S RUN TIME, CORE MOVES AND PREEMPTS IN THE LOG",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_thrinfo, have_thrinfo, 0, 0 },   /* R443 (port, 11-15): default 0 = dpl_thrinfo's initializer */
    { "farreplan", "FAR CARS RE-PLAN LESS (NOT EXACT)", "ON: FAR TRAFFIC RE-PLANS ITS ROUTE 2 / 3 TIMES LESS OFTEN (THE GAME'S OWN DELAY x2 / x3, 120 TICKS MAX)",
      PG_PERF, K_BOOL, 0, 1, 1, 0, NULL, ap_farreplan, have_farreplan, 0, 0 },   /* r335 (physics D6); r359: default ON (device 10-29 +5 %, user OK);
                                     * 11-11: default OFF again - it slows far civilians (target 30 / dur), until D6 v2 */
    { "farfrom", "RE-PLAN LESS FROM", "WHERE FAR CARS RE-PLAN LESS STARTS: x2 FROM THE FIRST DISTANCE, x3 FROM THE SECOND",
      PG_PERF, K_CHOICE, 0, 3, 1, 3, k_farfrom_l, ap_farfrom, have_farfrom, 0, 0 },   /* physics D6 v2 (11-11): the user's farther bands */
    { "nearfull", "NEAR TRAFFIC FULL RATE", "60 HZ: TRAFFIC CARS WITHIN 100 M DECIDE AT THE 120 HZ RATE (EXACT, MORE CORE 0 WORK)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_nearfull, have_nearfull, 0, 0 },   /* physics tick60 rev h (c) (11-11): default off until measured */
    { "walkgate", "IN-VEHICLE WALK FULL RATE", "60 HZ: PROMOTED CARS AND COPS CHECK THEIR PATH AT THE 120 HZ RATE (EXACT, MORE CORE 0 WORK)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_walkgate, have_walkgate, 0, 0 },   /* physics tick60 rev h (e) (11-11): default off until measured */
    { "walknear", "NEAR CARS WALK FULL RATE", "60 HZ: CARS WITHIN 30 M CHECK THEIR PATH AT THE 120 HZ RATE (EXACT; NO WOBBLE WHEN STOPPED)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_walknear, have_walknear, 0, 0 },   /* physics tick60 rev k (11-12): default on (initializer 1) */
    { "lights60", "LIGHTS AT FULL RATE", "60 HZ: TRAFFIC LIGHTS CHANGE AT THE 120 HZ TIMES (EXACT WHEN 60 HZ IS OFF)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_lights60, have_lights60, 0, 0 },   /* recchain tick60 rev j (a) (11-12): default on = the initializer */
    { "trig60", "TRIGGERS AT FULL RATE", "60 HZ: SWITCHES AND PICKUPS RE-CHECK AS OFTEN AS AT 120 HZ (EXACT WHEN 60 HZ IS OFF)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_trig60, have_trig60, 0, 0 },   /* recchain tick60 rev j (b) (11-12): default on = the initializer */
    { "chase60", "CHASE AIM AT FULL RATE", "60 HZ: CHASING CARS AIM WHERE THEIR TARGET WAS 0.25 S AGO, AS AT 120 HZ (EXACT WHEN 60 HZ IS OFF)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_chase60, have_chase60, 0, 0 },   /* recchain tick60 rev l (a) (11-13): default on = the initializer */
    { "chaset60", "CHASE TIMERS AT FULL RATE", "60 HZ: THE CHASE AI'S 3 S HOLD AND ITS AGE COUNT AT THE 120 HZ RATE (EXACT WHEN 60 HZ IS OFF)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_chaset60, have_chaset60, 0, 0 },   /* recchain tick60 rev l (b) (11-13): default on = the initializer */
    { "cop60", "COP TIMING AT FULL RATE", "60 HZ: COPS SPOT YOU AND REACT AS FAST AS AT 120 HZ (EXACT WHEN 60 HZ IS OFF)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_cop60, have_cop60, 0, 0 },   /* recchain cop60 (11-21): default on = the initializer; takes effect at once */
    { "cop60eval", "COP CHECKS AT FULL RATE", "60 HZ: COPS LOOK AND DECIDE AS OFTEN AS AT 120 HZ (EXACT WHEN 60 HZ IS OFF, MORE CORE 0 WORK)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_cop60eval, have_cop60eval, 0, 0, 0, NULL },   /* recchain cop60 package 2 (11-21; menu r2 11-30): default off = the initializer (core-0 rule) */
    { "vol2s", "SHADOW SHAPES IN ONE PASS", "ON: THE SHAPES THAT MAKE THE SHADOWS ARE DRAWN ONCE INSTEAD OF TWICE (THE SAME PICTURE, LESS WORK FOR THE DRAW CORE AND CORE 1)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_vol2s, always, 0, 0, 0, NULL },   /* GPU backend (12-24, BA433): default ON = the initializer; exact; read once a frame */
    { "count60", "COUNTDOWN AT FULL RATE", "60 HZ: THE LIGHTS AT A RACE START CHANGE EVERY SECOND, AS AT 120 HZ (EXACT WHEN 60 HZ IS OFF)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_count60, have_count60, 0, 0 },   /* coordinator (12-24, BA427): default on = the initializer; read at each light */
    { "weap60", "WEAPONS AT FULL RATE", "60 HZ: AUTOMATIC WEAPONS FIRE AS FAST AS AT 120 HZ AND LOSE THEIR AIM AS THERE, YOURS TOO (OFF: UP TO 1.5 TIMES AS FAST. EXACT WHEN 60 HZ IS OFF)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_weap60, have_weap60, 0, 0 },   /* recchain (12-24): default on = the initializer; read at each shot */
    { "wait60", "MISSION WAITS AT FULL RATE", "60 HZ: MISSIONS CHECK THEIR CONDITIONS AS OFTEN AS AT 120 HZ, MISSION FAILED COUNTS 5 SECONDS, NOT 10 (EXACT WHEN 60 HZ IS OFF)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_wait60, have_wait60, 0, 0 },   /* recchain (12-24): default on = the initializer; read at each step */
    { "fx60", "EFFECTS AT FULL RATE", "60 HZ: SMOKE AND SPARKS MOVE AS FAST AS AT 120 HZ (NO CHANGE WHEN 60 HZ IS OFF, MORE CORE 0 WORK)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_fx60, have_fx60, 0, 0, 0, NULL },   /* recchain (12-12): default off = the initializer, until the user has looked; takes effect at the next tick */
    { "inwalk", "INPUT WALK NATIVE", "READS THE CONTROLLER MAPS IN ONE NATIVE FUNCTION (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_inwalk, have_inwalk, 0, 0, 0, NULL },   /* recchain (12-11): default ON = the initializer; takes effect at the next walk; since 12-14 */
    { "sndidle", "SOUND SKIP IDLE VOICES", "THE 3D SOUND PASS STEPS OVER THE VOICES THAT DO NOT PLAY (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_sndidle, have_sndidle, 0, 0, 0, NULL },   /* recchain (12-12): default ON = the initializer; takes effect at the next call; since 12-14 */
    { "partnat", "PARTICLE BUILD NATIVE", "MAKES THE CORNERS OF SMOKE AND SPARK PARTICLES SEVERAL VALUES AT A TIME (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_partnat, have_partnat, 0, 0, 0, NULL },   /* recchain (12-12): default ON = the initializer; takes effect at the next call; since 12-14 */
    { "road", "ROAD STEP NATIVE", "LOOKS UP THE ROAD MAP FOR POLICE AND RACE DRIVERS IN ONE STEP (EXACT, LESS CORE 0 WORK IN A CHASE OR RACE)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_road, have_road, 0, 0, 0, NULL },   /* recchain (12-14): default off = the initializer; takes effect at the next call */
    { "water", "WATER NATIVE", "BUILDS THE RIVER'S WAVES IN ONE NATIVE LOOP (EXACT, LESS CORE 0 WORK NEAR WATER)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_water, have_water, 0, 0, 0, NULL },   /* material (12-12): default ON = the initializer; takes effect at the next frame with water; since 12-14 */
    { "meshnat", "MESH COPY NATIVE", "PACKS EFFECT AND WATER VERTICES SEVERAL VALUES AT A TIME (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_meshn, have_meshn, 0, 0, 0, NULL },   /* material (12-12): default ON = the initializer; takes effect at the next copy; since 12-14 */
    { "sincos", "SINE COSINE NATIVE", "SHORTER SINE AND COSINE, THE SAME VALUES (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_sincos, have_sincos, 0, 0, 0, NULL },   /* material (12-12): default ON = the initializer; takes effect at the next call; since 12-14 */
    { "emitnat", "EMITTER STEP NATIVE", "MAKES SMOKE AND SPARK PARTICLES IN ONE NATIVE FUNCTION (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_emitn, have_emitn, 0, 0, 0, NULL },   /* material (12-12): default off = the initializer; takes effect at the next emitter */
    { "groundnat", "GROUND QUERY NATIVE", "FINDS THE GROUND UNDER CARS AND PEOPLE IN ONE NATIVE FUNCTION (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_groundn, have_groundn, 0, 0, 0, NULL },   /* material (12-12): default off = the initializer; takes effect at the next query, on every thread (both give the same) */
    { "carsearch", "CAR SEARCH NATIVE", "FINDS WHAT LIES NEAR EACH WHEEL IN ONE NATIVE FUNCTION (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_searchn, have_searchn, 0, 0, 0, NULL },   /* m6 (12-14): default off = the initializer; read at each call, both ways leave the same state */
    { "contsnd", "CONTACT SOUND NATIVE", "PICKS THE SOUND OF TWO THINGS THAT TOUCH IN ONE NATIVE FUNCTION (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_csoundn, have_csoundn, 0, 0, 0, NULL },   /* m6 (12-14): the same */
    { "pairsnat", "PAIR WALK NATIVE", "FINDS WHICH CARS, PEOPLE AND WALLS CAN TOUCH IN TWO NATIVE FUNCTIONS (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_pairsn, have_pairsn, 0, 0, 0, NULL },   /* m6 (12-14): default off = the initializer; read at each of the two calls, both ways leave the same state */
    { "keysnat", "KEY SEARCH NATIVE", "FINDS PEOPLE'S ANIMATION KEYS WITH A NATIVE SEARCH (EXACT, LESS CORE 0 WORK WITH PEOPLE AROUND)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_keysn, have_keysn, 0, 0, 0, NULL },   /* m6 (12-16): default ON since R473 (BA323) = the initializer; read at each call */
    { "dsfast", "SOUND CALLS FAST PATH", "SHORTER LOOK-UPS BEHIND THE GAME'S SOUND CALLS (SAME SOUND, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_dsfast, have_dsfast, 0, 0, 0, NULL },   /* Port (12-18): default ON since R473 (BA323) = the initializer; read at each sound call */
    { "wssplit", "GROUND PASS SPLIT", "RUNS PART OF THE CARS' GROUND PASS ON A HELPER CORE (EXACT, LESS CORE 0 WORK)",
      PG_PERF, K_BOOL, 0, 1, 1, 1, NULL, ap_wss, have_wss, 0, 0, 0, NULL },   /* physics (12-18): default off = the initializer; read at each substep */
    { "wsorder", "GROUND SPLIT WORKER", "THE GROUND PASS SPLIT'S WORKER: 0 THEN 2 (CORE 3, CORE 2 INLINE BUILD) OR 1 (CORE 1)",
      PG_PERF, K_CHOICE, 0, 1, 1, 0, k_wsorder_l, ap_wsorder, have_wsorder, 0, 0, 0, NULL },   /* physics (12-18, BA287 leg arms A / B): default 0 = 0x31 = the initializer; read at each substep */
    { "animnat", "BONE KEYS NATIVE", "FINDS THE BONE ANIMATION'S KEY PAIRS WITH NATIVE CODE (EXACT, LESS CORE 0 WORK IN THE BONE PASS)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_animn, have_animn, 0, 0, 0, NULL },   /* recchain (12-17): default ON since R473 (BA323) = the initializer; read at each call */
    { "pathpt", "PATH POINT NATIVE", "FINDS THE NEAREST POINT ON A TRAFFIC LANE WITH A NATIVE SEARCH (EXACT, LESS CORE 0 WORK IN CHASES)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_pathpt, have_pathpt, 0, 0, 0, NULL },   /* physics (12-16, PH-31): default ON since R473 (BA323) = the initializer; read at each call */
    { "matprodn", "MATRIX PRODUCT NATIVE", "MULTIPLIES THE GAME'S MATRICES WITH A FASTER FUNCTION (EXACT, LESS CORE 0 WORK)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_matprodn, have_matprodn, 0, 0, 0, NULL },   /* material (12-12): default ON = the initializer; takes effect at the next product, on every thread (both give the same); since 12-14 */
    { "padhold", "PAD READ ONCE A FRAME", "ON: ONE CONTROLLER READING SERVES 16.7 MS (THE PAD'S OWN RATE), NOT 4 MS: THE TICKS OF A FRAME SEE THE SAME PRESSES",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_padhold, always, 0, 0 },   /* r354 (coordinator: ~11.5 pad reads a frame) */
    { "padrec", "PAD RECORD", "ON: PAD INPUT TO THE PAD REC FILE, FROM A SAVE. AT NEXT BOOT: FROM BOOT",
      PG_DBG, K_CHOICE, 0, 2, 1, 0, k_padrun_l, ap_padrec, have_padrec, 0, 0 },   /* R443 (port, 11-15): pad_rec.txt; not saved */
    { "padplay", "PAD REPLAY", "ON: THE PAD PLAY FILE DRIVES THE GAME. AT NEXT BOOT: FROM THE BOOT",
      PG_DBG, K_CHOICE, 0, 2, 1, 0, k_padrun_l, ap_padplay, have_padplay, 0, 0 },   /* R443 (port, 11-15): pad_play.txt; not saved */
    { "padinject", "PAD INJECT FILE", "ON: LOOKS FOR THE PAD INJECT FILE TWICE A SECOND (ON A HELPER THREAD, NOT THE GAME'S CORE)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_padinject, have_padinject, 0, 0 },   /* R443 (port, 11-15): default 1 = the initializer; not saved */
    { "testspin", "TEST SPIN", "1 MS: WAITS 1 MS ON THE GAME THREAD AT THE FIRST TICK OF EACH FRAME (A/B CONTROL, SAVED: SET IT BACK OFF)",
      PG_DBG, K_CHOICE, 0, 1, 1, 0, k_testspin_l, ap_testspin, have_testspin, 0, 0 },   /* R444 (port, 11-16): default 0 = the initializer; SAVED */
    { "tring", "SPAWN RING FOLLOWS DENSITY (NOT EXACT)", "ON: CARS APPEAR CLOSER AT LOW TRAFFIC DENSITY (THE SPAWN RING x SQRT(DENSITY), 0.5..1)",
      PG_PERF, K_BOOL, 0, 1, 1, 0, NULL, ap_tring, have_tring, 0, 0 },   /* r331 (physics L2); r392: default off again (the user, 11-03: no measured gain) */
    { "animlod", "ANIM LOD", "FAR CHARACTERS' SKELETONS UPDATE EVERY SECOND TIME BEYOND THE DISTANCE (NOT EXACT; OFF: EVERY TIME)",
      PG_PERF, K_CHOICE, 0, 3, 1, 0, k_animlod_l, ap_animlod, have_animlod, 0, 0 },   /* r331 (material D4) */
    { "skellod", "SKELETON LOD", "THE GAME'S OWN CHEAP SKELETONS: GAME = WHEN THE PLAYER GOES FASTER THAN 22; HALF / QUARTER THAT SPEED; ALWAYS (NOT EXACT)",
      PG_PERF, K_CHOICE, 0, 3, 1, 0, k_skellod_l, ap_skellod, have_skellod, 0, 0 },   /* r333 material skel lod */
    { "boxmemo", "BOX MEMO", "ON: THE TICK'S BOX TEST REUSES BOUNDS IT ALREADY COMPUTED FOR THE SAME BOX (EXACT; VERIFY: COMPUTES AND COMPARES)",
      PG_NAT, K_CHOICE, 0, 2, 1, 1, k_boxmemo_l, ap_boxmemo, have_boxmemo, 0, 0, 1 },   /* r333: default ON (a 10-27 keeper; sync so the default applies) */   /* r331 (material box memo) */
    { "camlosn", "LINE OF SIGHT EVERY N", "THE CAMERA CHECKS FOR WALLS LESS OFTEN. NOT EXACT: IT CAN REACT TO A NEW WALL A LITTLE LATE. LOOK AT WALLS, TUNNELS, ALLEYS. OFF: AS THE GAME",
      PG_PERF, K_CHOICE, 0, 3, 1, 3, k_camlosn_l, ap_camlosn, have_camlosn, 0, 0 },   /* material (11-05) */
    { "camtyped", "CAMERA TYPED", "ON: THE CAMERA'S LINE-OF-SIGHT CHECKS RUN AS TYPED C (EXACT; OFF: THE GAME'S CODE AS LIFTED)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_camtyped, have_camtyped, 0, 0 },   /* P2 (10-30): camera rows */
    { "camtime", "CAMERA TYPED TIMING", "ON: THE CAMERA CONTROLLER'S MS A FRAME IN THE LOG EVERY 5 S (WITH CAMERA TYPED ON OR OFF)",
      PG_NAT, K_BOOL, 0, 1, 1, 0, NULL, ap_camtime, have_camtime, 0, 0 },   /* P2 (10-30): camera rows' timers */
    { "camupd", "CAMERA UPDATE TYPED", "ON: THE CAMERA UPDATE RUNS AS TYPED C, ITS CONTROLLER CALL DIRECT WITH CAMERA TYPED (EXACT; OFF: AS LIFTED)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_camupd, have_camupd, 0, 0 },   /* r385: default ON again: Physics' pops fix in r384, on from user play, no log read; not verified across all states. r380-r384 default OFF: the old row froze when seated in a car (0x1C8029) */   /* P2 (10-30): camera update row (default off: host neutral) */   /* r360: default ON (device 10-29) */
    { "camutime", "CAMERA UPDATE TIMING", "ON: THE CAMERA UPDATE'S MS A FRAME IN THE LOG EVERY 5 S (WITH CAMERA UPDATE TYPED ON OR OFF)",
      PG_NAT, K_BOOL, 0, 1, 1, 0, NULL, ap_camutime, have_camutime, 0, 0 },   /* P2 (10-30): camera update timers */
    { "g22", "TICK SLOT 22 TYPED", "ON: THE SECOND TICK'S SLOT-22 UPDATE (0x12FB90) RUNS AS TYPED C (EXACT; OFF: AS LIFTED)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_g22, have_g22, 0, 0 },   /* P2 (10-30): tick slot 22 row (default off: device A/B) */
    { "g22time", "TICK SLOT 22 TIMING", "ON: THE SLOT-22 UPDATE'S MS A FRAME IN THE LOG EVERY 5 S (WITH TICK SLOT 22 TYPED ON OR OFF)",
      PG_NAT, K_BOOL, 0, 1, 1, 0, NULL, ap_g22time, have_g22time, 0, 0 },   /* P2 (10-30): its timers */
    { "e9", "VTABLE E9EB0 TYPED", "ON: THE METHODS 0xE9EB0 AND 0xD16D0 RUN AS TYPED C (EXACT; OFF: AS LIFTED)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_e9, have_e9, 0, 0 },   /* P2 (10-30): vtable E9EB0 rows (default off: device A/B) */
    { "e9time", "VTABLE E9EB0 TIMING", "ON: THE TWO METHODS' MS A FRAME IN THE LOG EVERY 5 S (WITH VTABLE E9EB0 TYPED ON OR OFF)",
      PG_NAT, K_BOOL, 0, 1, 1, 0, NULL, ap_e9time, have_e9time, 0, 0 },   /* P2 (10-30): their timers */
    { "d2f00", "PERIODIC LIST TYPED", "ON: THE WORLD UPDATE'S PERIODIC LIST 0xD2F00 RUNS AS TYPED C (EXACT; OFF: AS LIFTED)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_d2f00, have_d2f00, 0, 0 },   /* P2 (11-18): default OFF = dpl_d2f00_typed's initializer 0 (device A/B) */
    { "bd210", "WORLD BD210 TYPED", "ON: THE WORLD UPDATE'S CALL 0xBD210 AND ITS TWO METHODS RUN AS TYPED C (EXACT; OFF: AS LIFTED)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_bd210, have_bd210, 0, 0 },   /* P2 (10-30): world BD210 rows (default off: device A/B) */
    { "bd210time", "WORLD BD210 TIMING", "ON: 0xBD210'S MS A FRAME IN THE LOG EVERY 5 S (WITH WORLD BD210 TYPED ON OR OFF)",
      PG_NAT, K_BOOL, 0, 1, 1, 0, NULL, ap_bd210time, have_bd210time, 0, 0 },   /* P2 (10-30): their timers */
    { "plytyped", "PLAYER TYPED", "ON: THE PLAYER'S INPUT QUERIES AND CONTROL STEPS RUN AS TYPED C (EXACT; OFF: THE GAME'S CODE AS LIFTED)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_plytyped, have_plytyped, 0, 0 },   /* material (10-29): player rows */
    { "plytime", "PLAYER TYPED TIMING", "ON: THE PLAYER ROWS' MS A FRAME IN THE LOG EVERY 5 S (WITH PLAYER TYPED ON OR OFF)",
      PG_NAT, K_BOOL, 0, 1, 1, 0, NULL, ap_plytime, have_plytime, 0, 0 },   /* material (10-29): player rows' timers */
    { "upd14split", "CHARACTER UPDATE SPLIT", "ON: THE CHARACTER UPDATE (0x14AC60) TIMES EACH OF ITS 40 CALLS INTO THE LOG'S 5 S SPLIT LINE. COSTS ABOUT 0.8 MS A FRAME WHILE ON: FOR TIMING RUNS ONLY. EXACT",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_upd14split, have_upd14split, 0, 0, 0, NULL },   /* R447 (recchain staged_upd14split, 11-17): default 0 = the initializer; SAVED */
    { "qvtyped", "QUAD VERTS TYPED", "ON: THE QUAD-VERTEX EMITTER (0x26C6F0) RUNS AS TYPED C (EXACT; OFF: THE GAME'S CODE AS LIFTED)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_qvtyped, have_qvtyped, 0, 0 },   /* recchain (10-29): quad verts row */
    { "qvtime", "QUAD VERTS TIMING", "ON: THE QUAD-VERTEX ROW'S MS A FRAME IN THE LOG EVERY 5 S (WITH QUAD VERTS TYPED ON OR OFF)",
      PG_NAT, K_BOOL, 0, 1, 1, 0, NULL, ap_qvtime, have_qvtime, 0, 0 },   /* recchain (10-29): its timers */
    { "hqtyped", "HUD QUADS TYPED", "ON: THE HUD ITEMS' QUAD BUILD (0x251A80) RUNS AS TYPED C (EXACT; OFF: THE GAME'S CODE AS LIFTED)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_hqtyped, have_hqtyped, 0, 0 },   /* recchain (10-30): HUD quads row */
    { "hqtime", "HUD QUADS TIMING", "ON: THE HUD QUAD ROW'S MS A FRAME IN THE LOG EVERY 5 S (WITH HUD QUADS TYPED ON OR OFF)",
      PG_NAT, K_BOOL, 0, 1, 1, 0, NULL, ap_hqtime, have_hqtime, 0, 0 },   /* recchain (10-30): its timers */
    { "oityped", "OCC INSTANCES TYPED", "ON: THE RENDER FRAME'S INSTANCE LOOP (0x1E3B60) RUNS AS TYPED C (EXACT; OFF: THE GAME'S CODE AS LIFTED)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_oityped, have_oityped, 0, 0 },   /* recchain (10-30): occ instances row */
    { "oitime", "OCC INSTANCES TIMING", "ON: THE INSTANCE LOOP ROW'S MS A FRAME IN THE LOG EVERY 5 S (WITH OCC INSTANCES TYPED ON OR OFF)",
      PG_NAT, K_BOOL, 0, 1, 1, 0, NULL, ap_oitime, have_oitime, 0, 0 },   /* recchain (10-30): its timers */
    { "bd780t", "WORLD UPDATE TIMER", "ON: TIMES THE WORLD UPDATE 0xBD780 AND ITS CALLS (B9390, B9580, 11DAB0, 1C7780 ...), MS A FRAME IN THE LOG EVERY 5 S (A TEST, OFF BY DEFAULT)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_bd780t, have_bd780t, 0, 0 },   /* M4 BD780 TIMER */
    { "fxt", "FX TYPED", "ON: THE EFFECTS STEP (0x11DAB0, ONCE A TICK) RUNS AS TYPED C (EXACT). OFF: THE ORIGINAL CODE",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_fxt, have_fxt, 0, 0 },          /* M4 FX TYPED (default 1) */
    { "fxtt", "FX TYPED TIMING", "ON: TIMES THE EFFECTS STEP, MS A FRAME IN THE LOG EVERY 5 S (TYPED OR OFF)",
      PG_NAT, K_BOOL, 0, 1, 1, 0, NULL, ap_fxtt, have_fxt, 0, 0 },         /* M4 FX TYPED (default 0) */
    { "auxmark", "REGION MARKS", "ON: THE DRAW CORE'S GAME CALLS WRITE THE REGION'S OWN MARK SLOT, READ ONLY BY CRASH.TXT (OFF: NOT IN NORMAL BUILDS)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_auxmark, have_auxmark, 0, 0 },   /* r308; R449 (F-3): ON writes xv_mark_slot[XV_MARK_REGION], not the shared xv_cur_fn */
    { "paramsviews", "PARAMS VIEWS", "WITH PARAMS FUSED: THE PARAMETER DRAWS READ THEIR CONSTANTS IN PLACE (EXACT; A TEST)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_paramsviews, have_paramsviews, 0, 0 },   /* r307 (material cut 1 views); default ON 11-12 (R436 A/B neutral, exact) */
    { "drwrap", "DR WRAPPERS", "ON: THE DRAW RUN'S WRAPPERS AS PLAIN C (EXACT; A TEST)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_drwrap, have_drwrap, 0, 0 },   /* r301 (physics DR) */
    { "drbegin", "DR BEGIN", "ON: THE DRAW RUN'S BEGIN AS PLAIN C (EXACT; A TEST)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_drbegin, have_drbegin, 0, 0 },   /* r301 (physics DR) */
    { "vmprof", "VM PROFILER", "ON: SAMPLES WHERE EVERY THREAD REALLY IS (CAPUNLOCKER); OFF: WRITES VMPROF.BIN FOR TOOLS/VMPROF.PY",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_vmprof, have_vmprof, 0, 0 },   /* r290 */
    { "crashh", "CRASH HANDLER (KUBRIDGE)", "ON: A CRASH WRITES ITS PC, THREAD AND GAME FUNCTION TO CRASH.TXT, IN THE LOG AT THE NEXT BOOT (NEEDS KUBRIDGE)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_crash, have_crash, 0, 0 },   /* r374 K5d (dpl_crash.c; registered at boot by dpl_main.c) */
    { "pmu", "PMU COUNTERS (LIBPERF)", "EVERY 5 S EACH THREAD'S CPU COUNTERS IN THE LOG: CORE (IPC, CACHE MISSES, STALLS), MEMORY, SYNC. LOADS AT THE NEXT BOOT (NEEDS LIBPERF IN UR0:TAI)",
      PG_DBG, K_CHOICE, 0, 3, 1, 0, k_pmu_l, ap_pmu, have_pmu, 0, 0 },   /* r379 (the coordinator 10-30; dpl_pmu.c) */
    { "hitch", "HITCH LOG", "5 S LOG LINES: FRAMES OVER 100/150/300 MS, THE 3 SLOWEST AND WHY",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_hitch, have_hitch, 0, 0 },   /* R443 (port, 11-15): dpl_hitch.c, logging only; default 0 = its initializer */
    { "abrow", "A/B ROW", "FLIPS THE ROW CHOSEN HERE BETWEEN ITS VALUE NOW AND ITS TEST VALUE EVERY A/B PERIOD OF PLAY, EACH FLIP IN THE LOG (A/B LEGS IN ONE DRIVE). OFF: THE ROW BACK. NOT SAVED",
      PG_DBG, K_CHOICE, 0, (int16_t)(sizeof k_ab / sizeof k_ab[0]), 1, 0, k_abrow_l, ap_abrow, always, 0, 0 },   /* E2 (R428) */
    { "abper", "  A/B PERIOD", "SECONDS OF PLAY IN EACH A/B LEG (THIS MENU, THE PAUSE MENU AND LOADING DON'T COUNT). NOT SAVED",
      PG_DBG, K_CHOICE, 0, 3, 1, 2, k_abper_l, ap_abper, always, 0, 0 },   /* E2 (R428) */
    { "gxmprof", "RENDER THREAD PROFILER", "ON: THE RENDER THREAD'S STAGE TIMES IN THE LOG (1 DRAW IN 8 TIMED; ~2 MS A FRAME ON THE DRAW CORE)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_gxmprof, have_gxmprof, 0, 0 },   /* r275 */
    { "gxmown", "GXM OWNER CHECK", "ON: GXM CALLS OFF THE RENDER THREAD LOGGED ONCE A SITE. TEST: ONE FAKE",
      PG_DBG, K_CHOICE, 0, 2, 1, 0, k_gxmown_l, ap_gxmown, have_gxmown, 0, 0 },   /* R443 (port, 11-15): dpl/dpl_gxmown.c (-DDPL_GXM_OWNER=ON builds); not saved */
    { "recfast", "RECORD CUTS", "ON: FASTER DRAW RECORDING ON THE DRAW CORE (THE SAME PICTURE)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_recfast, have_recfast, 0, 0 },   /* r294 (gxm7) */
    { "rqwake", "RENDER WAKE", "HOW OFTEN THE DRAW CORE WAKES THE RENDER THREAD; FEWER WAKES = LESS SYSTEM CALL TIME",
      PG_DBG, K_CHOICE, 0, 3, 1, 2, k_rqwake_l, ap_rqwake, have_rqwake, 0, 0 },   /* r294 (gxm7) */
    { "reclate", "INPUTS ON RENDER THREAD", "ON: THE DRAWS' VERTEX INPUTS ARE BUILT ON THE RENDER THREAD (CORE 1), NOT THE DRAW CORE",
      PG_DBG, K_CHOICE, 0, 2, 1, 1, k_reclate_l, ap_reclate, have_reclate, 0, 0 },   /* r306 (gxm10) */
    { "reclidx", "LATE INDICES", "ON: THE RENDER THREAD (CORE 1) READS THE DRAWS' INDICES, NOT THE DRAW CORE. VERIFY: COPIED AS BEFORE AND COMPARED (TEST)",
      PG_DBG, K_CHOICE, 0, 2, 1, 1, k_reclidx_l, ap_reclidx, have_reclidx, 0, 0, 0, NULL },   /* gxm45 (R449, 11-17); default 1 from R453 (B6 WIN, 11-21) = dpl_rec_lidx's initializer; SAVED */
    { "drawmerge", "DRAW MERGE", "ON: A DRAW EQUAL TO THE ONE BEFORE IS DRAWN WITH IT (FEWER DRAWS ON THE DRAW CORE); VERIFY: CHECKED, SLOWER",
      PG_DBG, K_CHOICE, 0, 4, 1, 0, k_merge_l, ap_merge, have_merge, 0, 0 },   /* gxm11; gxm16: 3 / 4 */
    { "vchashpf", "VERTEX HASH PREFETCH", "ON: THE RENDER THREAD'S VERTEX STREAM CHECKS ASK FOR THEIR MEMORY AHEAD (SAME RESULTS, FASTER)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_vchashpf, have_vchashpf, 0, 0 },   /* gxm15 */
    { "vccdram", "VERTEX CACHE CDRAM FALLBACK", "ON: WHEN THE GPU RAM HEAP IS FULL, CONVERTED VERTICES GO TO CDRAM (16 MB KEPT FREE THERE)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_vccdram, have_vccdram, 0, 0 },   /* gxm17 */
    { "ringcdram", "RING OVERFLOW TO CDRAM", "ON: A FULL VERTEX RING SPILLS TO CDRAM. OFF: THOSE DRAWS DROP (SKY BLINK)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_ringcdram, have_ringcdram, 0, 0, 0, NULL },   /* gxm55 (R458): default 1; SAVED */
    { "vcquiet", "VERTEX CACHE SHORT LOG QUIET", "ON: ONE LOG LINE A BURST OF GPU MEMORY SHORTAGES, FEWER CLEAN-UP WALKS; OFF: A LINE AND A WALK EACH",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_vcquiet, have_vcquiet, 0, 0 },   /* gxm17 */
    { "fxhook", "FX STORE LOG", "ON: LOGS THE EFFECT STORES OF THE LIGHT-SET DIAGNOSTIC ([FXSTORE] LINES; ~0.7 MS A FRAME ON THE DRAW CORE)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_fxhook, have_fxhook, 0, 0 },   /* r296 (gxm8) */
    { "xglnolock", "NO LOCK A RECORD (OWN GPU LAYER)", "ON: THE RENDER THREAD SKIPS THE PER-RECORD LOCK (NO-VITAGL BUILDS ONLY)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_xglnolock, have_xglnolock, 0, 0 },   /* r276 */
    { "zclip", "FAR CITY NEAR CULL", "THE GAME'S DEPTH CLIP. OFF: FAR LOW-DETAIL CITY DRAWN UP CLOSE (BLUR)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_zclip, always, 0, 0 },
    { "vpexact", "VIEWPORT HALF PIXELS", "ON: VIEWPORTS EXACTLY HALF THEIR SIZE EACH WAY (THE XBOX RULE). OFF: THE OLD INTEGER HALVES (ODD SIZES SQUEEZED UP TO A PIXEL), BOUNDS DROP DROPS NOTHING. ACTS AT THE NEXT SWAP (NEXT FRAME)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_vpexact, have_vpexact, 0, 0, 0, NULL },   /* gxm53 (R455, 11-22): default 1 = xgl_vp_exact's initializer; SAVED; live, latched at each swap (gxm53 rev 3) */
    { "vpreset", "VIEWPORT RESET ON TARGET SWITCH", "ON: A TARGET SWITCH RESETS THE VIEWPORT (THE XBOX RULE)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_vpreset, have_vpreset, 0, 0, 0, NULL },   /* H6 (R458): default 1; SAVED */
    { "vsfix", "LOADED VERTEX PROGRAMS", "OFF: DRAWS KEEP THE PROGRAM SELECTED, NOT THE ONE LOADED (FLAT CITY)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_vsfix, always, 0, 0 },
    { "setuprt", "DRAW SETUP ON RENDER THREAD", "SHADER CHOICE PER DRAW ON THE RENDER THREAD (CORE {R}), NOT THE GAME'S CORE 0",
      PG_PORT, K_BOOL, 0, 1, 1, 1, NULL, ap_setup_rt, always, 0, 0 },
    { "vscdelta", "SEND CHANGED CONSTANTS ONLY", "A DRAW CARRIES ONLY THE SHADER CONSTANTS THAT CHANGED (LESS COPYING)",
      PG_PORT, K_BOOL, 0, 1, 1, 1, NULL, ap_vsc, always, 0, 0 },
    { "vscdedup", "SKIP UNCHANGED CONSTANTS", "SHADER CONSTANT UPLOADS THAT CHANGE NOTHING ARE DROPPED (~3/4 OF THEM)",
      PG_PORT, K_BOOL, 0, 1, 1, 1, NULL, ap_dedup, have_dedup, 0, 0 },
    { "defer", "VERTEX INPUTS ON RENDER THREAD", "VERTEX CONVERSION ON THE RENDER THREAD (CORE {R}), NOT THE GAME'S CORE 0",
      PG_PORT, K_BOOL, 0, 1, 1, 1, NULL, ap_defer, always, 0, 0 },
    { "defertex", "TEXTURES ON RENDER THREAD", "TEXTURE COPIES ON THE RENDER THREAD (CORE {R}), NOT THE GAME'S CORE 0",
      PG_PORT, K_BOOL, 0, 1, 1, 1, NULL, ap_defertex, always, 0, 0 },
    { "par", "WORKER CORE FOR DECOMP CODE", "THE BATCH CULL SPLIT WITH CORE {W}: SLOWER THAN ONE CORE FOR NOW (OFF BY DEFAULT)",
      PG_NAT, K_BOOL, 0, 1, 1, 0, NULL, ap_par, have_par, 0, 0 },   /* r239: off (r238 device A/B: worker mode 1.8x per object) */
    { "timers", "DECOMP TIMERS", "ON: PER-FUNCTION TIMING IN THE LOG, FOR A TIMING RUN (SLOWER; OFF AT EVERY BOOT). AT NEXT BOOT: OFF NOW, ON FROM THE NEXT BOOT'S FIRST FRAME, THAT BOOT ONLY (FOR A REPLAY)",
      PG_NAT, K_CHOICE, 0, 2, 1, 0, k_padrun_l, ap_timers, have_timers, 0, 0, 1 },   /* R446: AT NEXT BOOT (pad_boot.txt "timers") */   /* r247: off (a probe costs ~1.2 us on the device), sync: applied at boot */
    { "fixdt", "FIXED DT (REPLAY)", "A FIXED GAME STEP EACH FRAME, FOR PAD REPLAYS: SLOW MOTION WHEN SLOW (OFF AT EVERY BOOT)",
      PG_DBG, K_CHOICE, 0, 3, 1, 0, k_fixdt, ap_fixdt, have_fixdt, 0, 0 },   /* recchain (11-15, E5): src/dpl_fixeddt_hle.c; a replay sets dpl_fixdt_hz at boot */
    { "paramsplit", "SETTER TIMERS (TIMING RUN)", "TIMES EACH SHADER PARAMETER SETTER A DRAW; COSTS A LITTLE, KEEP OFF",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_params_split, have_params_split, 0, 0 },
    { "arenacopy", "OFFLOAD: ARENA COPY", "THE RECORD ARENA COPIED INTO THE NEXT BLOCK AT EACH HAND-OFF (KEEP ON)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_arena_copy, have_offload_dbg, 0, 0 },
    { "arenaskip", "OFFLOAD: ARENA COPY SKIP", "THE ARENA COPY SKIPS WHAT NO FRAME WROTE SINCE ITS LAST COPY (EXACT; OFF: ALL OF IT)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_arena_skip, have_arena_skip, 0, 0 },   /* recchain (10-30): K2 step 1 */
    { "viewrebase", "OFFLOAD: VIEW REBASE", "RECORDS USE THE VIEW SNAPSHOTS OF THE HAND-OFF (KEEP ON, OFF IS FOR DEBUG)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_view_rebase, have_offload_dbg, 0, 0 },
    { "staging", "OFFLOAD: STAGING COPIES", "DYNAMIC GEOMETRY COPIED AT EACH HAND-OFF (KEEP ON; OFF: NEXT FRAME'S DRAWN)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_staging, have_staging, 0, 0 },
    { "upranges", "OFFLOAD: STAGING BYTE RANGES", "THE STAGING COPIES MOVE ONLY THE BYTES WRITTEN, NOT WHOLE PAGES (EXACT; OFF: PAGES)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_up_ranges, have_up_ranges, 0, 0 },   /* recchain (10-30): K2 S byte ranges */
    { "snapall", "OFFLOAD: SAVE ALL 16 VIEWS", "THE HAND-OFF SAVES CAMERA VIEWS 4-15 TOO (TEST FOR THE CAR DISTANCE BUG)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_snapall, have_snapall, 0, 0 },
    { "afterframe", "OFFLOAD: DRAW AFTER THE FRAME", "OWN CORE TEST: THE DRAWS WAIT FOR THE NEXT FRAME'S START TO FINISH (SLOW)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_afterframe, have_afterframe, 0, 0 },
    { "postpos", "OFFLOAD: DRAW AFTER POSITION", "WITH DRAW AFTER THE FRAME: WHERE IN THE NEXT FRAME'S START THE DRAWS RUN",
      PG_DBG, K_CHOICE, 0, 33, 1, 0, k_postpos_l, ap_postpos, have_postpos, 0, 0 },
    { "heaplock", "HEAP LOCK", "THE GAME'S MEMORY ALLOCATOR UNDER A LOCK (FOR TICK THREAD ON; A TEST)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_heaplock, have_heaplock, 0, 0 },
    { "heapnow", "  HEAP LOCK NOW", "TICK THREAD ON ALWAYS LOCKS THE ALLOCATOR, WHATEVER THE ROW ABOVE SAYS",
      PG_DBG, K_INFO, 0, 2, 1, 0, k_heapnow_l, NULL, have_heaplock, 0, 0, 0, heapnow_state },
    { "cullsplit", "CULL SPLIT", "TIMES THE CULL BATCHES' STEPS FOR THE LOG (A MEASUREMENT)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_cullsplit, have_cullsplit, 0, 0 },
    { "paramsnative", "PARAMS NATIVE", "THE SHADER PARAMETER SETTERS AS NATIVE C (OFF: THE GENERATED ONES, AS BEFORE)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_paramsnative, have_paramsnative, 0, 0 },
    { "paramsdirect", "PARAMS DIRECT", "THE PARAMS DRAWS CALL THEIR SETTERS DIRECTLY (OFF: EVERY CALL THROUGH THE GAME'S TABLE)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_paramsdirect, have_paramsdirect, 0, 0 },
    { "spawnhoist", "SPAWN HOIST", "THE TRAFFIC SPAWNER'S AGENT CHECK DONE ONCE A LOOP, NOT PER AGENT (A TEST; OFF: AS BEFORE)",
      PG_NAT, K_BOOL, 0, 1, 1, 0, NULL, ap_spawnhoist, have_spawnhoist, 0, 0 },
    { "cullnative", "CULL NATIVE", "THE BATCH CULL'S PER-OBJECT LOOP AS PLAIN C, ~40% FASTER (OFF: AS BEFORE)",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_cullnative, have_cullnative, 0, 0, 1 },   /* r253: on (device x0.61 on the serial cull, r251); sync: the file's own 0 is overridden at boot */
    { "cullnative1", "CULL NATIVE 1", "ONE OBJECT'S CULL TESTS (VIEW, ROOM, OCCLUDERS) AS PLAIN C (A TEST; OFF: AS BEFORE)",
      PG_NAT, K_BOOL, 0, 1, 1, 0, NULL, ap_cullnative1, have_cullnative1, 0, 0 },
    { "chaselog", "CHASE LOG", "ONE LINE A SECOND IN THE LOG ABOUT THE CAR A MISSION LETS YOU CHASE (PLACE, SPEED, DISTANCE). CHANGES NOTHING IN THE GAME",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_chaselog, have_chaselog, 0, 0 },   /* recchain (12-24): default on = the initializer; read once a frame */
    { "box99370", "BOX TEST NATIVE", "THE TICK'S BOX TEST 0x99370 AS PLAIN C (OFF: THE TYPED COPY), FOR AN A/B",
      PG_NAT, K_BOOL, 0, 1, 1, 1, NULL, ap_box99370, have_box99370, 0, 0 },   /* r277 */
    { "updefer", "DEFER USER-POINTER DRAWS", "THEIR VERTICES CONVERTED ON THE RENDER THREAD (OFF: ON THE DRAWING THREAD, AS BEFORE)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_updefer, have_updefer, 0, 0 },
    { "raddsplit", "RECORD SPLIT", "TIMES THE RECORD ADDS' STEPS FOR THE LOG: EVERY CALL, OR ONLY THE BATCH CULL'S",
      PG_DBG, K_CHOICE, 0, 2, 1, 0, k_raddsplit_l, ap_raddsplit, have_raddsplit, 0, 0 },
    { "viewswap", "OFFLOAD: VIEW SWAP TEST", "WITH A POSITION (213) OR SYNC: THE DRAWS SEE THE SAVED VIEW OBJECTS' PARTS",
      PG_DBG, K_CHOICE, 0, 6, 1, 0, k_viewswap_l, ap_viewswap, have_viewswap, 0, 0 },
    { "remaplag", "OFFLOAD: REMAP LAG TEST", "DRAW PASSES OFF ONLY: SHADER CHOICES ONE FRAME LATE, AS ON (CAR BUG TEST)",
      PG_DBG, K_BOOL, 0, 1, 1, 0, NULL, ap_remaplag, have_remaplag, 0, 0 },
    { "upincr", "OFFLOAD: COPY CHANGES ONLY", "THE HAND-OFF COPIES ONLY GEOMETRY CHANGED SINCE THE LAST (KEEP ON)",
      PG_DBG, K_BOOL, 0, 1, 1, 1, NULL, ap_upincr, have_upincr, 0, 0 },
    { "freecam", "FREE CAMERA", "LEFT STICK MOVE, RIGHT STICK LOOK, R UP, L DOWN, SQUARE FAST; THE CAR GETS NO INPUT",
      PG_SPEC, K_BOOL, 0, 1, 1, 0, NULL, ap_freecam, have_freecam, 0, 0 },
    { "fclook", "  FREE CAMERA CONTROLS", "MODERN: STICKS AS IN A MODERN GAME (LOOK AND MOVE THE WAY YOU PUSH)",
      PG_SPEC, K_CHOICE, 0, 2, 1, 2, k_fclook_l, ap_fclook, have_freecam, 0, 0 },
    { "warp", "  PLAYER TO CAMERA", "IN FREE CAMERA: YOU (OR YOUR CAR) 5 M IN FRONT OF THE CAMERA, FACING THE WAY IT LOOKS; FREE CAMERA OFF",
      PG_SPEC, K_CHOICE, 0, 1, 1, 0, k_warp_l, ap_warp, have_warp, 0, 0 },   /* r318 (dev tools warp) */
    { "eranow", "ERA NOW", "THE GAME'S ERA (THE PROGRESS OBJECT'S ERA DWORD)",
      PG_SPEC, K_INFO, 0, 2, 1, 0, k_era_now_l, NULL, have_era, 0, 0, 0, era_state },
    { "era", "SWITCH ERA", "THE GAME'S OWN THEN / NOW SWITCH WHEN THE MENU CLOSES (A LOAD); PAUSED: WHEN YOU RESUME; NOT SAVED",
      PG_SPEC, K_CHOICE, 0, 2, 1, 0, k_era_l, ap_era, have_era, 0, 0 },
    { "erasave", "ERA SWITCH SAVES", "ON: SAVE BEFORE SWITCHING (AS THE GAME DOES); OFF: THE OTHER ERA LOADS ITS LAST SAVE",
      PG_SPEC, K_BOOL, 0, 1, 1, 0, NULL, ap_erasave, have_era, 0, 0 },
    { "spawn", "SPAWN CAR", "A CAR OF THIS TYPE APPEARS IN FRONT OF THE CAMERA WHEN THE MENU CLOSES",
      PG_SPEC, K_CHOICE, 0, 96, 1, 0, k_car_l, ap_spawn, have_spawn, 0, 0 },
    { "spawnmission", "  SPAWN AS MISSION CAR", "ON: MADE AS A MISSION'S CAR, SO YOU CAN GET IN; OFF: THE OLD WAY (YOU CAN'T)",
      PG_SPEC, K_BOOL, 0, 1, 1, 1, NULL, ap_spawnmission, have_spawnmission, 0, 0 },
    { "enterlog", "ENTER LOG", "LOGS EACH TRY TO GET INTO A CAR: WHICH CARS WERE FOUND AND WHY ONE WAS NOT PICKED",
      PG_SPEC, K_BOOL, 0, 1, 1, 0, NULL, ap_enterlog, have_enterlog, 0, 0 },
    { "spawnground", "  SPAWN ON GROUND", "ON: THE CAR IS PUT ON THE GROUND UNDER THE CAMERA (A CAR LEFT IN THE AIR CAN'T BE ENTERED)",
      PG_SPEC, K_BOOL, 0, 1, 1, 1, NULL, ap_spawnground, have_spawnground, 0, 0 },
    { "spawnactor", "  SPAWN ACTOR SETUP", "ON: A MISSION CAR IS SET UP AS THE GAME'S OWN VEHICLES ARE (CONTROLS, DAMAGE)",
      PG_SPEC, K_BOOL, 0, 1, 1, 1, NULL, ap_spawnactor, have_spawnactor, 0, 0 },
    { "spawnenter", "  SPAWN ENTERABLE", "ON: A SPAWNED CAR CAN BE ENTERED WITH TRIANGLE AT A DOOR (OFF: THE OLD SPAWN)",
      PG_SPEC, K_BOOL, 0, 1, 1, 1, NULL, ap_spawnenter, have_spawnenter, 0, 0 },   /* r277 */
    { "despawn", "REMOVE SPAWNED CAR", "THE LAST CAR SPAWNED HERE GOES (NOT THE ONE YOU ARE IN)",
      PG_SPEC, K_CHOICE, 0, 1, 1, 0, k_despawn_l, ap_despawn, have_spawn, 0, 0 },
    { "startcar", "START CAR", "YOUR CAR AT THE NEXT LEVEL LOAD (RESTART OR ERA SWITCH); -: THE GAME'S OWN",
      PG_SPEC, K_CHOICE, 0, 96, 1, 0, k_car_l, ap_startcar, have_startcar, 0, 0 },
    { "character", "CHARACTER", "PLAY AS THEM: ON FOOT AT ONCE, IN A CAR WHEN YOU GET OUT; KEPT AT LEVEL LOADS",
      PG_SPEC, K_CHOICE, 0, CHAR_ROWS - 1, 1, 0, (const char *const *)k_char_l, ap_character, have_character, 0, 0 },
    { "charnow", "  CHARACTER AT ONCE", "OFF: THE NEW CHARACTER ONLY FROM THE NEXT LEVEL LOAD (RESTART OR ERA SWITCH)",
      PG_SPEC, K_BOOL, 0, 1, 1, 1, NULL, ap_charnow, have_charnow, 0, 0 },
    { "jump", "MISSION JUMP (TEST)", "UNTESTED: MARKS THE EARLIER MISSIONS DONE AND SWITCHES ERA - SAVE FIRST",
      PG_CHEAT, K_CHOICE, 0, 33, 1, 0, (const char *const *)k_jump_l, ap_jump, have_mission, 0, 0 },   /* r224: back, the passes held on core 0 (the r222 crashes: dpl_offload_hold_inline) */
    { "cheat0", "BODY SNATCHERS", "THE 666-MILE MODE (IN RETAIL IT SWAPS NO BODIES: USE CHARACTER ON THE SPECIAL PAGE)",
      PG_CHEAT, K_BOOL, 0, 1, 1, 0, NULL, ap_cheat0, always, 0, 0 },
    { "cheat1", "INDESTRUCTIBLE CARS", "ROLLBAR", PG_CHEAT, K_BOOL, 0, 1, 1, 0, NULL, ap_cheat1, always, 0, 0 },
    { "cheat2", "INFINITE AMMO", "GUNBELT", PG_CHEAT, K_BOOL, 0, 1, 1, 0, NULL, ap_cheat2, always, 0, 0 },
    { "cheat3", "INFINITE NITRO", "ZOOMZOOM", PG_CHEAT, K_BOOL, 0, 1, 1, 0, NULL, ap_cheat3, always, 0, 0 },
    { "cheat4", "INVINCIBILITY", "IRONMAN (OTHER CHEATS MAY NOT WORK WITH IT, AS IN THE GAME)",
      PG_CHEAT, K_BOOL, 0, 1, 1, 0, NULL, ap_cheat4, always, 0, 0 },
    { "cheat5", "WEAK COP CARS", "KEYSTONE", PG_CHEAT, K_BOOL, 0, 1, 1, 0, NULL, ap_cheat5, always, 0, 0 },
    { "cheat6", "FREE GARAGE", "TOOLEDUP: ZERO COST", PG_CHEAT, K_BOOL, 0, 1, 1, 0, NULL, ap_cheat6, always, 0, 0 },
    { "cheat7", "GANG WARFARE", "THE GANG WARFARE MILESTONE MODE", PG_CHEAT, K_BOOL, 0, 1, 1, 0, NULL, ap_cheat7, always, 0, 0 },
    { "cheat8", "NIGHT NIGHT", "ALWAYS NIGHT (THE 700-MILE MODE)", PG_CHEAT, K_BOOL, 0, 1, 1, 0, NULL, ap_cheat8, always, 0, 0 },
    { "cheat9", "SHORTEST DAY", "VERY SHORT DAYS (THE 800-MILE MODE)", PG_CHEAT, K_BOOL, 0, 1, 1, 0, NULL, ap_cheat9, always, 0, 0 },
    { "cheat10", "ALL WEAPONS", "GUNRANGE (GIVEN AT THE NEXT MISSION START OR GARAGE VISIT)",
      PG_CHEAT, K_BOOL, 0, 1, 1, 0, NULL, ap_cheat10, always, 0, 0 },
    { "cheat11", "ALL VEHICLES", "CARSHOW", PG_CHEAT, K_BOOL, 0, 1, 1, 0, NULL, ap_cheat11, always, 0, 0 },
    { "tickcap", "MAX CATCH-UP A FRAME", "WITH REAL-TIME GAME SPEED ON: THE MOST GAME TIME ONE FRAME MAY CATCH UP; BELOW 1 / THIS FPS THE GAME SLOWS. WITH IT OFF THIS CHANGES LITTLE",
      PG_PORT, K_CHOICE, 0, 3, 1, 0, k_cap, ap_cap, have_cap, 0, 0 },
    { "restart", "RESTART NOW", "AT MENU CLOSE: SAVES THE SETTINGS AND RESTARTS THE GAME, SO THE NEXT-START ROWS TAKE EFFECT ({N}). PROGRESS SINCE THE GAME'S LAST SAVE IS LOST",
      PG_PORT, K_CHOICE, 0, 1, 1, 0, k_restart_l, ap_restart, have_restart, 0, 0, 0, NULL },   /* ideas_1129 RESTART NOW (Port): unsaved, no global; 16 fields */
};
#define NOPTS (sizeof g_opts / sizeof g_opts[0])
/* ideas_1129 RESTART NOW: the rows that act only at the next start. This boot's value of each is its row after options.txt and
 * the boot starts' fix passes (restart_capture, dpl_menu_frame's first pass); the boot's own readers took the same file
 * (tick60 here at frame 1, arena1mb in vita/dpl_main.c, pmu in dpl/dpl_pmu.c, all through dpl_safe_read), so they agree.
 * rule 0: any change; 1: off at boot, on now (PMU COUNTERS 1..3 switch live once libperf is loaded); 2: AT NEXT BOOT now
 * (the row already wrote pad_boot.txt). Not here: crashh (live), shaderboot (a new eboot's first start only). Rev 2: checked
 * on the chain base 0a87adb05845 (vsremap, vjgs, t21lh, carshadow act at once): no new next-start row. A NEW next-start row
 * adds its key here in the same build. */
static const struct { const char *key; int rule; } k_restart_rows[] = {
    { "tick60", 0 }, { "arena1mb", 0 }, { "logahead", 0 }, { "pmu", 1 }, { "padrec", 2 }, { "padplay", 2 }, { "timers", 2 } };
enum { RESTART_ROWS = (int)(sizeof k_restart_rows / sizeof k_restart_rows[0]) };
static short g_restart_ix[RESTART_ROWS], g_restart_self = -1;
static int g_restart_boot[RESTART_ROWS], g_restart_ready;
static void restart_capture(void)
{
    for (unsigned r = 0; r < RESTART_ROWS; ++r) {
        g_restart_ix[r] = -1;
        for (unsigned i = 0; i < NOPTS; ++i)
            if (!strcmp(g_opts[i].key, k_restart_rows[r].key)) { g_restart_ix[r] = (short)i; g_restart_boot[r] = g_opts[i].v; }
    }
    for (unsigned i = 0; i < NOPTS; ++i) if (!strcmp(g_opts[i].key, "restart")) g_restart_self = (short)i;
    g_restart_ready = 1;
}
static int restart_rows(char *names, unsigned cap)
{
    unsigned n = 0, o = 0;
    if (names && cap) names[0] = 0;
    if (!g_restart_ready) return 0;
    for (unsigned r = 0; r < RESTART_ROWS; ++r) {
        if (g_restart_ix[r] < 0) continue;
        const opt_t *p = &g_opts[g_restart_ix[r]];
        if (!p->avail()) continue;
        const int b = g_restart_boot[r], v = p->v, rule = k_restart_rows[r].rule;
        if (rule == 0 ? v == b : rule == 1 ? b || !v : v != 2) continue;
        ++n;
        if (names && o + strlen(p->key) + 3 < cap) o += (unsigned)snprintf(names + o, cap - o, "%s%s", o ? ", " : "", p->key);
    }
    return (int)n;
}
static void restart_avail_update(void)   /* build(): the menu is open */
{
    g_restart_avail = restart_rows(NULL, 0) > 0;
    if (!g_restart_avail && g_restart_self >= 0) g_opts[g_restart_self].v = g_opts[g_restart_self].was = 0;   /* hidden: a set request drops */
}

/* r356 (coordinator 10-29: with LIGHT SLOTS on, dpl_group_g went to 0 a few frames in, with no menu action): the
 * live globals behind a set of rows against the rows' values, at the menu's open and close and every 5 s. A
 * difference that no menu action explains is a host-memory overwrite - logged as [fail]. */
extern uint32_t dpl_skyenv_timing __attribute__((weak)), dpl_camlos_timing __attribute__((weak)),
                dpl_player_timing __attribute__((weak)), dpl_bd780_timing __attribute__((weak));
extern int dpl_skyenv_typed __attribute__((weak)), dpl_camlos_typed __attribute__((weak)), dpl_player_typed __attribute__((weak));
extern int dpl_carv_typed __attribute__((weak));        /* M4 (10-30): CAR VISUAL TYPED */
extern uint32_t dpl_carv_timing __attribute__((weak));  /* M4 (10-30): CAR VISUAL TIMING */
extern int dpl_pad_hold;
extern uint32_t dpl_tick_frames __attribute__((weak)), dpl_tick_skipped __attribute__((weak));
static void switch_check(const char *when)
{
    static const struct { const char *key; const volatile void *g; int map; } k_sw[] = {   /* map: 0 v != 0, 1 v - 1, 2 !v, 3 v == 1, 4 v, 5 v == 2 ? 2 : v - 1 */
        { "groupg", &dpl_group_g, 0 }, { "groupgw", &dpl_group_g_worker, 1 }, { "skytime", &dpl_skyenv_timing, 0 },
        { "camtime", &dpl_camlos_timing, 0 }, { "plytime", &dpl_player_timing, 0 }, { "pedfart", &dpl_pedfar_timing, 0 },
        { "bd780t", &dpl_bd780_timing, 0 }, { "skytyped", &dpl_skyenv_typed, 0 }, { "camtyped", &dpl_camlos_typed, 0 },
        { "plytyped", &dpl_player_typed, 0 }, { "reflections", &dpl_reflections_off, 2 }, { "padhold", &dpl_pad_hold, 0 },
        { "fastpages", &dpl_fast_pages, 0 },
        { "carvtyped", &dpl_carv_typed, 0 }, { "carvtime", &dpl_carv_timing, 0 },   /* M4 (10-30) */
        { "qvtyped", &dpl_quadv_typed, 0 }, { "qvtime", &dpl_quadv_timing, 0 },   /* recchain (10-30) */
        { "hqtyped", &dpl_hudq_typed, 0 }, { "hqtime", &dpl_hudq_timing, 0 },   /* recchain (10-30) */
        { "oityped", &dpl_occinst_typed, 0 }, { "oitime", &dpl_occinst_timing, 0 },   /* recchain (10-30) */
        { "drawnoclk", &xd3d_draw_noclock, 0 },   /* r413 (port) */
        { "padrec", &dpl_pad_rec, 3 }, { "padplay", &dpl_pad_play, 3 }, { "padinject", &dpl_pad_inject, 0 },   /* R443 (port, 11-15): map 3, AT NEXT BOOT is 0 */
        { "sweeptyped", &dpl_sweep_typed, 0 }, { "testspin", &dpl_test_spin, 0 }, { "freezetest", &dpl_freeze_test, 4 },   /* R444 (port, 11-16; coordinator: sweeptyped read back too) */
        { "boxreject", &dpl_boxreject, 0 }, { "boxskip", &dpl_boxrej_skipcall, 0 },   /* R445 (port, 11-16): BOX SKIP default ON */
        { "vscstore", &dpl_fx_vscstore, 4 },   /* R456 (port, 11-22): VSC DIRECT STORE; the global holds the row's 0 / 1 / 2 */
        { "night4000", &dpl_radd_night4000, 4 },   /* P2 (11-21; r3 11-25): NIGHT RECORDS NATIVE; the global holds the row's 0 / 1 / 2 */
        { "vjc1", &dpl_vehjob_c1share, 4 },   /* P2 (11-26): VEHICLE JOB CORE-1 SHARE; the global holds the row's 25..150 */
        { "vjsteal", &dpl_vehjob_jsteal, 0 }, { "vjhsteal", &dpl_vehjob_hsteal, 0 },   /* P2 (11-26): VEHICLE JOB STEAL */
        { "vjgs", &dpl_vehjob_gsites, 0 },   /* P2 (11-28): A3 GUARD SITES */
        { "t21lh", &dpl_t21_lhits, 0 },   /* P2 (11-30): T2.1 LAYOUT HITS */
        { "lcsplit", &dpl_vehjob_lcsplit, 0 },   /* PH-23 (12-15): LIGHT CACHE SPLIT */
        { "lcpriv", &dpl_vehjob_lcpriv, 0 },   /* PH-27 (12-16, ADD96 BA112): LIGHT CACHE PRIVATE */
        { "nearjob", &dpl_nearjob, 4 },   /* M4 (12-24, ADD96 BA416): NEAR CARS IN THE CAR JOB; the global holds the row's 0 / 1 / 2 */
        { "partk", &dpl_radd_partk, 0 },   /* recchain B4 (11-26): PART CHECKS FAST; map 0 */
        { "vol2s", &dpl_vol2s, 0 }, { "vjspan", &dpl_vehjob_span, 0 }, { "vjhand", &dpl_vehjob_hand, 0 }, { "carhand", &dpl_carhand, 0 },   /* P2 (12-11): VEHICLE JOB SPAN BUILD; map 0 */
        { "boundsdrop", &dpl_bounds_drop, 4 },   /* gxm51 (R455, 11-22): BOUNDS DROP; the global holds the row's 0 / 1 / 2 */
        { "k0memo", &dpl_k0memo, 0 },   /* GPU backend (12-16): K0 DRAW MEMO (gxm88) */
        { "menufps", &dpl_menu_fps, 4 },   /* GPU backend (12-16): MENU FRAME RATE (gxm86); the global holds the row's 30 / 60 */
        { "bdwdtime", &dpl_bd_wdtime, 0 },   /* GPU backend (12-16): WOULD-DROP TIME (gxm85) */
        { "bdrefbox", &dpl_bd_refbox, 4 },   /* GPU backend (12-16): REFERENCED BOX (gxm89); the global holds the row's 0 / 1 / 2 */
        { "freuse", &xgl_freuse, 4 },   /* R445 (port, 11-16): FRAGMENT UNIFORM REUSE default ON; the global holds the row's 0 / 1 / 2 */
        { "fastcopy", &xv_fm_movs_on, 0 },   /* coordinator (12-16): FAST COPIES (E4) */
        { "vpexact", &xgl_vp_exact, 0 },   /* gxm53 (R455, 11-22): VIEWPORT HALF PIXELS; map 0: the global 1 at ON, 0 at OFF */
        { "ringcdram", &dpl_repack_cdram, 0 },   /* gxm55 (R458, 11-27): RING OVERFLOW TO CDRAM; map 0 */
        { "vpreset", &xd3d_vp_reset_rt, 0 },   /* H6 (R458, 11-27): VIEWPORT RESET ON TARGET SWITCH; map 0 */
        { "fastshadow", &dpl_fast_shadows, 0 },   /* R457 (port, 11-22): FAST SHADOWS; map 0 (skipped while not offered) */
        { "shadowdist", &dpl_shadow_dist, 4 },   /* R458 (port, 11-27): SHADOW DISTANCE; map 4: the global holds the row's 0..3 */
        { "bldshadow", &dpl_shadow_buildings, 0 }, { "carshadow", &dpl_vehicle_shadow_mode, 5 },   /* R459 (material 11-26): BUILDING / CAR SHADOWS; map 0 / map 5 (R460: ALL -1, OFF 0, PLAYER ONLY 2) */
        { "timers", &dpl_slot3_split, 3 }, { "timers", &dpl_fxlist_split, 3 }, { "timers", &dpl_sky_split, 3 },   /* M6 (11-16): on only at ON (1) */
        { "timers", &dpl_cam_split, 3 }, { "timers", &dpl_heap_split, 3 }, { "timers", &dpl_imgfind_timing, 3 },   /* M6 (11-29): on only at ON (1); dpl_enterlog_sites none (ENTER LOG) */
        { "realtime", &dpl_realtime, 0 },   /* R446 (port, 11-16): REAL-TIME GAME SPEED */
        { "timers", &dpl_draw_timing, 3 },   /* R446 (port, 11-16): DECOMP TIMERS, map 3: AT NEXT BOOT is 0 now */
        { "upd14split", &dpl_upd14_split, 0 },   /* R447 (port, 11-17): CHARACTER UPDATE SPLIT */
        { "audiolw", &dpl_audio_lw, 0 },   /* A9 (port, 11-17): AUDIO LOCK LW */
        { "fastmix", &dpl_audio_fastmix, 0 },   /* A9b (port, 11-17): FAST AUDIO MIX */
        { "reclidx", &dpl_rec_lidx, 4 },   /* gxm45 (R449, 11-17): LATE INDICES; the global holds the row's 0 / 1 / 2 */
        { "aelide", &dpl_atest_elide, 4 },   /* gxm46 (R449, 11-17): ALPHA TEST ELISION; the global holds the row's 0 / 1 / 2 */
        { "matdefer", &dpl_matdefer, 0 },   /* R450 (port, 11-17): MATRICES ON RENDER THREAD (held at 0 by matdefer_refuse: row and global both 0) */
        { "logahead", &dpl_log_ahead, 0 },   /* PO-21 (port, 12-14): LOG SPACE AHEAD; map 0 */
        { "shaderboot", &dpl_shader_bootcompile, 0 },   /* R457 (port, 11-22): COMPILE SHADERS AT BOOT; map 0 */
        { "vsremap", &dpl_vs_remap, 0 },   /* PO-7 (port, 11-30): VERTEX CONSTANTS PACKED (gxm58 B2); map 0 */
        { "roadshine", &dpl_road_shine, 4 },   /* GPU backend (12-24): ROAD SHINE (gxm107); the global holds the row's 0 / 1 / 2 */
        { "ownglow", &dpl_own_glow, 0 }, { "ownblur", &dpl_own_blur, 0 },   /* GPU backend (12-24): GLOW, SPEED BLUR (gxm108); map 0 */
        { "roadstr", &dpl_road_str, 0 },   /* GPU backend (12-22): ROAD REFLECTION STRENGTH (gxm94); map 0 */
        { "roadrefl", &dpl_road_refl, 4 },   /* GPU backend (12-22): ROAD REFLECTIONS (gxm93); map 4: the global holds the row's 0..2 (gxm97) */
        { "rain", &dpl_rain, 4 }, { "movielight", &dpl_movie_light, 0 }, { "saturation", &dpl_saturation, 4 }, { "nightlight", &dpl_night_light, 4 }, { "wheelfx", &dpl_wheel_fx, 0 }, { "carmirror", &dpl_car_mirror, 0 }, { "hdmodels", &dpl_hdmodels, 4 }, { "hdpaint", &dpl_hdpaint, 4 }, { "carenv", &dpl_car_env, 4 }, { "vitabtn", &dpl_vita_icons, 0 }, { "dialog", &dpl_dialog_proto, 0 }, { "menulevel", &dpl_menu_level, 0 }, { "snowlvl", &dpl_snow_lvl, 4 }, { "snowday", &dpl_snow_day, 4 }, { "splashr", &dpl_splash_rain, 4 }, { "splashs", &dpl_splash_snow, 4 }, { "wetold", &dpl_wet_old, 4 },   /* GPU backend (12-23): WEATHER (gxm97, gxm100), map 4: the global holds the row's 0..2; WHEEL SPRAY + TRACKS, map 0; SNOW ON THE GROUND, WATER / SNOW FROM THE WHEELS, map 4; WET ROAD SHADER, map 4: the global holds the row's 0..2 (gxm99) */
        { "fogkey", &dpl_fog_key, 0 },   /* GPU backend (12-23): FOG KEYED SHADERS (gxm96); map 0 */
        { "psfast", &dpl_ps_fastprec, 0 },   /* GPU backend (12-21): PIXEL SHADERS FAST (gxm92); map 0 */
        { "viewrec", &dpl_viewrec_nat, 0 },   /* M6 (12-21, BA332): DRAW RECORDS NATIVE; map 0 */
        { "hudev", &dpl_hudev_nat, 0 },   /* M6 (12-22, BA336 5): HUD EVENTS NATIVE; map 0 */
        { "occnat", &dpl_occ_nat, 0 },   /* M6 (12-22, BA371): OCCLUSION SHAPES NATIVE; map 0 */
        { "drseries", &dpl_draw_series, 4 },   /* port (12-11): DRAW SERIES (gxm69); the global holds the row's 0..3 */
        { "vcdigest", &dpl_vc_digest, 0 },   /* R450 (port, 11-17): VERTEX CONSTANT DIGEST (skipped until the GPU's symbol exists; the row
                                                 * is its only setter: no rtrig key, GPU_HALF_SPEC 6 / review L3) */
        { "inwalk", &dpl_inwalk, 0 }, { "cop60eval", &dpl_tick60_copeval, 0 }, { "count60", &dpl_tick60_count, 0 }, { "wait60", &dpl_wait60, 0 }, { "weap60", &dpl_weap60, 0 }, { "chaselog", &dpl_chaselog, 0 }, { "dqpin", &xgl_dq_pin, 4 }, { "water", &dpl_water_native, 0 }, { "meshnat", &dpl_mesh_native, 0 }, { "sincos", &dpl_sincos_native, 0 },   /* port (12-11): the batch's rows */
        { "emitnat", &dpl_emit_native, 0 }, { "animnat", &dpl_animnat_native, 0 }, { "wssplit", &dpl_ws_split, 0 }, { "vjshop", &dpl_vehjob_shop, 0 }, { "dsfast", &dpl_ds_fast, 0 }, { "keysnat", &dpl_keysearch_native, 0 }, { "pathpt", &dpl_phys236750_native, 0 }, { "pairsnat", &dpl_pairs_native, 0 }, { "carsearch", &dpl_search_native, 0 }, { "contsnd", &dpl_csound_native, 0 }, { "groundnat", &dpl_ground_native, 0 }, { "sndidle", &dpl_snd_idle, 0 }, { "partnat", &dpl_part_native, 0 }, { "fx60", &dpl_tick60_fx, 0 }, { "matprodn", &dpl_matprod_native, 0 },   /* port (12-12): the rows of the build after R461 */
        { "memrows", &dpl_member_rows, 4 }, { "mrproj", &dpl_member_rows_proj, 0 }, { "mrinst", &dpl_member_rows_inst, 0 }, { "matswitch", &dpl_matswitch, 0 },   /* material (12-14, MA-22): MEMBER ROWS; the global holds the row's 0..2 */
        { "drdoor", &dpl_series_door, 4 },   /* port (12-14): SERIES DOOR (gxm75 + MA-23); the global holds the row's 0 / 1 / 2 */
        { "flaretest", &dpl_flare_test, 4 },   /* GPU backend (12-14): FLARE TEST (gxm78); the global holds the row's 0 / 1 / 2 */
        { "sertex", &dpl_series_tex, 4 },   /* GPU backend (12-15): SERIES TEXTURE (gxm80); the global holds the row's 0 / 1 / 2 / 3 (gxm104) */
        { "volbias", &dpl_vol_bias, 4 },   /* GPU backend (12-15): SHADOW VOLUME BIAS (gxm79); the global holds the row's 0..6 */
        { "setupfast", &dpl_setup_fast, 4 },   /* port (12-14): SETUP FAST (MA-21); the global holds the row's 0 / 1 / 2 */
        { "road", &dpl_road_native, 0 },   /* port (12-14): ROAD STEP NATIVE (RC-15) */
        { "sortregion", &dpl_offload_sort_region, 0 },   /* PO-5e (port, 11-30): SORT ON DRAW CORE, default 1 = the Vita initializer 1u; map 0 */
        { "raynat", &dpl_ray_native, 0 }, { "fxglow", &dpl_fxglow_native, 0 }, { "ringclr", &dpl_ringclr_native, 0 }, { "pathnat", &dpl_pathnat_native, 0 }, { "cullall", &dpl_cullnat_native, 0 }, { "sprnat", &dpl_sprnat_native, 0 }, { "boxnat", &dpl_boxes_native, 0 }, { "motnat", &dpl_motion_native, 0 }, { "solvnat", &dpl_solver_native, 0 }, { "posenat", &dpl_pose_native, 0 }, { "sndnat", &dpl_sndnat_native, 0 }, { "sort2a", &dpl_sort_native_2a, 0 }, { "sortearly", &dpl_offload_sort_early, 0 }, { "rblist", &dpl_offload_rebase_list, 0 },   /* M4-14 (12-14) */
        { "copyearly", &dpl_offload_copy_early, 4 },   /* M4-14 part 3 (12-14): the global holds the row's 0 / 1 / 2 */
    };
    unsigned bad = 0, seen = 0, out = 0, o_ = 0;   /* port (12-11): the rows looked at, and the names of the others (not in this build, or not offered) */
    char no[200]; no[0] = 0;
#define SW_OUT() do { ++out; if (o_ + 24u < sizeof no) o_ += (unsigned)snprintf(no + o_, sizeof no - o_, " %s", k_sw[i].key); } while (0)
    for (unsigned i = 0; i < sizeof k_sw / sizeof k_sw[0]; ++i) {
        if (!k_sw[i].g) { SW_OUT(); continue; }
        const opt_t *o = NULL;
        for (unsigned j = 0; j < NOPTS; ++j) if (!strcmp(g_opts[j].key, k_sw[i].key)) { o = &g_opts[j]; break; }
        if (!o || (o->avail && !o->avail())) { SW_OUT(); continue; }
        ++seen;
        const int live = *(const volatile int *)k_sw[i].g;
        const int want = k_sw[i].map == 5 ? (o->v == 2 ? 2 : o->v - 1) : k_sw[i].map == 1 ? o->v - 1 : k_sw[i].map == 2 ? !o->v : k_sw[i].map == 3 ? o->v == 1 : k_sw[i].map == 4 ? o->v : o->v != 0;
        if (live != want) {
            ++bad;
            MLOG("[fail] switch check (%s): %s row %d but its global is %d (expected %d)\n", when, k_sw[i].key, o->v, live, want);
        }
    }
#undef SW_OUT
    if (!seen) MLOG("[fail] switch check (%s): no row was looked at\n", when);
    else if (!bad && strcmp(when, "5 s")) MLOG("switch check (%s): all %u globals match their rows; not looked at %u:%s\n", when, seen, out, out ? no : " -");
}
static int g_loaded;

static void opt_reset(const char *key)           /* a one-shot row (the dev tools) back to its default after its action */
{
    for (unsigned i = 0; i < NOPTS; ++i)
        if (!strcmp(g_opts[i].key, key)) { g_opts[i].v = g_opts[i].dflt; g_opts[i].was = g_opts[i].dflt; return; }
}
static void opt_set_max(const char *key, int max)
{
    for (unsigned i = 0; i < NOPTS; ++i)
        if (!strcmp(g_opts[i].key, key)) {
            g_opts[i].max = (int16_t)max;
            if (g_opts[i].v > max) g_opts[i].v = g_opts[i].dflt;
            return;
        }
}
/* the rows that act once and must not come back at the next boot */
static int opt_unsaved(const char *key)
{
    static const char *const k[] = { "gxd", "era", "freecam", "warp", "spawn", "despawn", "startcar", "jump", "character",
        "tickmode", "timers", "fixdt", "tickoverlap", "deferupdate", "tickmid", "cowbench", "jobbench", "gxmprof", "vmprof", "crashtest", "freezetest",   /* an experiment: a crash in ON must not come back at every boot */
        "gxmown",             /* R443 (port, 11-15): GXM OWNER CHECK (~0.3 ms a frame on core 1 when on): every boot starts off, like gxmprof */
        "audiolw",            /* A9 v2 (port, 11-17; review L1): AUDIO LOCK LW, a lock experiment: every boot starts off (an ON that hangs before the menu must not come back) */
        "fastmix",            /* R449 (A9b L2): FAST AUDIO MIX; R457 (B4 2): default ON, still unsaved: every boot starts ON */
        "abrow", "abper",     /* E2 (R428): a reboot never starts alternating */
        "padrec", "padplay", "padinject",   /* R443 (port, 11-15): a boot never records or replays, and pad_inject.txt works after it */
        "matdefer", "vcdigest",     /* R450 (port, 11-17): MATRICES ON RENDER THREAD (an experiment) and its digest (a test): every boot starts OFF */
        "restart" };                /* ideas_1129 RESTART NOW (Port): an action: every boot starts at "-" */
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; ++i) if (!strcmp(key, k[i])) return 1;
    return 0;
}
static void start_values(void);
static void opts_defaults(void)
{
    for (unsigned i = 0; i < NOPTS; ++i) {
        if (!strcmp(g_opts[i].key, "gxd")) {   /* r280: the path the renderer starts on (own layer: GXM direct), named for this build */
            g_opts[i].dflt = (int16_t)dpl_render_get(DPL_RS_GXD);
            if (have_xglnolock()) g_opts[i].labels = k_gxd_own_l;
        }
        if (!strcmp(g_opts[i].key, "gxmprof") && have_vcstream() && &dpl_gxm_prof)   /* r288: the build's default (release 0) */
            g_opts[i].dflt = (int16_t)(dpl_gxm_prof != 0);
        g_opts[i].v = g_opts[i].dflt; g_opts[i].was = g_opts[i].dflt;
    }
    start_values();
}
/* rows whose switch starts at another value in its own file than the menu's default: a saved value equal to the
 * default was never applied, so the switch kept the file's value after every boot (found 10-30 on r369: PEDESTRIANS
 * TYPED and CAMERA UPDATE TYPED ran off with the menu showing ON). Applied once at the first pass, default or not. */
/* RELEASE 0.9 (port, 12-24, the user's words): the user's own settings are the defaults. The switches of these rows still start at the old
 * default (k_start, below); opts_apply compares with that, so a row at its new default is applied as the user's saved value was: at the first
 * pass and at every frame after it. A row whose default moves again: change its row only; a new switch: initializer = default, no entry. */
static const char *const k_boot_apply[] = { "f4sky", "f4worker", "tick60",
    "traffic", "peds", "fastshadow", "lowlodhigh", "logfile", "menufps", "vsremap", "roadstr", "psfast", "sertex",
    "vehnative", "night4000", "bdrefbox", "fastcopy", "carvtyped", "dqpin", "fastpages", "holeskip", "vehjob", "vehjobdraws",
    "vjparts", "lcsplit", "lcpriv", "vjlate", "litter", "partcull", "debris", "bigcache", "realtime", "props0n",
    "props0t", "farfrom", "nearfull", "walkgate", "cop60eval", "fx60", "road", "emitnat", "groundnat", "carsearch",
    "contsnd", "pairsnat", "wssplit", "camlosn", "g22", "e9", "d2f00", "bd210", "vccdram", "osd",
    "roadshine",
};   /* r373: cullnative +
    rebasert initializers fixed at the source; drwrap / drbegin are 1 in the port build (the 0s are harness only).
    "farreplan" left 11-11 (default 0 = its initializer; D6 slows far civilians until v2). boxmemo left in r410 (Material:
    dpl_box99370_memo = 1 at the source); pedtyped / camupd left after it (their Vita initializers are 1, the 0s harness only).
    "tick60" stays: its initializer equals the default, but ap_tick60 must run at the first pass to call dpl_tick60_boot. */
static const struct { const char *key; int16_t start; } k_start[] = {
    { "traffic", 1 }, { "peds", 1 }, { "fastshadow", 0 }, { "lowlodhigh", 1 }, { "logfile", 1 }, { "menufps", 60 }, { "vsremap", 0 }, { "roadstr", 0 },
    { "psfast", 0 }, { "sertex", 0 }, { "vehnative", 0 }, { "night4000", 0 }, { "bdrefbox", 0 }, { "fastcopy", 0 }, { "carvtyped", 0 }, { "dqpin", 0 },
    { "fastpages", 0 }, { "holeskip", 0 }, { "vehjob", 0 }, { "vehjobdraws", 0 }, { "vjparts", 1 }, { "lcsplit", 0 }, { "lcpriv", 0 }, { "vjlate", 0 },
    { "litter", 0 }, { "partcull", 0 }, { "debris", 0 }, { "bigcache", 0 }, { "tick60", 0 }, { "realtime", 0 }, { "props0n", 3 }, { "props0t", 3 },
    { "farfrom", 1 }, { "nearfull", 0 }, { "walkgate", 0 }, { "cop60eval", 0 }, { "fx60", 0 }, { "road", 0 }, { "emitnat", 0 }, { "groundnat", 0 },
    { "carsearch", 0 }, { "contsnd", 0 }, { "pairsnat", 0 }, { "wssplit", 0 }, { "camlosn", 0 }, { "g22", 0 }, { "e9", 0 }, { "d2f00", 0 },
    { "bd210", 0 }, { "vccdram", 0 }, { "osd", 1 }, { "roadshine", 0 },
};
static int16_t g_start[sizeof g_opts / sizeof g_opts[0]];   /* the value a row's switch starts at: its default, or k_start's */
static void start_values(void)
{
    for (unsigned i = 0; i < NOPTS; ++i) g_start[i] = g_opts[i].dflt;
    for (unsigned k = 0; k < sizeof k_start / sizeof k_start[0]; ++k) {
        unsigned i = 0;
        while (i < NOPTS && strcmp(g_opts[i].key, k_start[k].key)) ++i;
        if (i < NOPTS) g_start[i] = k_start[k].start; else MLOG("[fail] defaults: no row %s\n", k_start[k].key);
    }
}
/* LOW-LOD STATICS AT HIGH LOD is an entry of the game's table (2), which only a change writes: its default OFF goes in when the table is first seen */
static int lowlod_off(void)
{
    for (unsigned i = 0; i < NOPTS; ++i) if (g_opts[i].apply == ap_lowlod) return !g_opts[i].v;
    return 0;
}
static int boot_apply_row(const char *key)
{
    for (unsigned k = 0; k < sizeof k_boot_apply / sizeof k_boot_apply[0]; ++k)
        if (!strcmp(key, k_boot_apply[k])) return 1;
    return 0;
}
/* R443 (port, 11-15): FIXED DT. While the replay clock is on (dpl_fixdt_hz != 0; xk_fixdt.h, weak until linked)
 * the rows that read live state beside core 0 are refused: each goes back to its exact value 0. TICK THREAD at every
 * value but OFF: SYNC TEST runs the tick batch on the second guest context (core 2) while core 0 waits, ON runs it there
 * beside the frame, and ORDER TEST runs a call as SYNC TEST whenever it cannot run it itself (loads, menus: decomp
 * dpl_ticksched_hle.c sched_on), so guest clock and sound calls would come from the tick thread. VEHICLES OWN CORE
 * (NOT EXACT) too (the coordinator may drop it later). Checked before every apply (the boot's saved options, a menu
 * change) and at each frame start (the clock came on later: the row's own apply switches it off at the next opts_apply,
 * the usual change path), so it holds whether the replay sets the clock before the first apply (dpl_main, before the
 * guest runs) or after. The exact jobs stay (DRAW PASSES OWN CORE, SKY JOB, par, group G, M6 ground ahead). Off: two
 * loads (the switch, the kept count). A refused row keeps its saved value: options_save writes the value from before the
 * refusal while the row is still at the refused 0 (as A/B ROW's row saves leg A), so a replay leaves options.txt as it
 * was. Cleared when the user sets the row to another value (saved as set, and refused again if it is a refused value)
 * or when FIXED DT goes off (the rows then save as they are). */
static const struct { const char *key; int16_t from; } k_fixdt_refused[] = {   /* values >= from depend on timing */
    { "m7lag", 1 }, { "physlag", 1 }, { "vjlate", 1 }, { "tickmode", 1 }, { "tickoverlap", 1 }, { "tickmid", 1 },
    { "vehjob", 1 }, { "vjshop", 1 }, { "realtime", 1 },   /* R446: REAL-TIME GAME SPEED (inert under FIXED DT anyway) */
    { "flaretest", 1 } };   /* Port (12-15, ADD96 BA43): FLARE TEST GPU / FORCED FULL - the glow's answer comes from GPU timing; its guest table 0x3EDC60 is hashed by REPLAY CHECK */
enum { FIXDT_NR = sizeof k_fixdt_refused / sizeof k_fixdt_refused[0] };
static short g_fixdt_ix[FIXDT_NR];                       /* the rows in g_opts (-1: not in this menu), set at the first ON call */
static struct { int kept, v; } g_fixdt_keep[FIXDT_NR];   /* kept: refused, v its value from before the refusal */
static unsigned g_fixdt_nkept;
static int fixdt_saved_v(const opt_t *o)                 /* options_save: the value to write for o */
{
    if (g_fixdt_nkept && o->v == 0)
        for (unsigned k = 0; k < FIXDT_NR; ++k)
            if (g_fixdt_keep[k].kept && g_fixdt_ix[k] >= 0 && o == &g_opts[g_fixdt_ix[k]]) return g_fixdt_keep[k].v;
    return o->v;
}
static int fixdt_refuse(void)
{
    if (!xk_fixdt_on()) {
        if (g_fixdt_nkept) { memset(g_fixdt_keep, 0, sizeof g_fixdt_keep); g_fixdt_nkept = 0; }   /* FIXED DT off: nothing kept */
        return 0;
    }
    static int ixed;
    if (!ixed) {
        ixed = 1;
        for (unsigned k = 0; k < FIXDT_NR; ++k) {
            g_fixdt_ix[k] = -1;
            for (unsigned i = 0; i < NOPTS; ++i) if (!strcmp(g_opts[i].key, k_fixdt_refused[k].key)) g_fixdt_ix[k] = (short)i;
            if (g_fixdt_ix[k] < 0) MLOG("[fail] FIXED DT: no row %s in the menu: not refused\n", k_fixdt_refused[k].key);
        }
    }
    int n = 0;
    for (unsigned k = 0; k < FIXDT_NR; ++k) {
        opt_t *const o = g_fixdt_ix[k] >= 0 ? &g_opts[g_fixdt_ix[k]] : NULL;
        if (!o || !o->avail()) continue;
        if (o->v < k_fixdt_refused[k].from) {
            if (o->v != 0 && g_fixdt_keep[k].kept) { g_fixdt_keep[k].kept = 0; --g_fixdt_nkept; }   /* set in the menu to a value not refused */
            continue;
        }
        if (!g_fixdt_keep[k].kept) { g_fixdt_keep[k].kept = 1; ++g_fixdt_nkept; }
        g_fixdt_keep[k].v = o->v;                        /* the first refusal's value, or the one the user set since */
        MLOG("%s refused: FIXED DT (REPLAY) is on\n", o->key);
        MLOG("%s = %d (was %d)\n", o->key, 0, o->v);
        o->v = 0;
        ++n;
    }
    return n;
}
/* R450 (port, 11-17): MATRICES ON RENDER THREAD held at 0 while SEND CHANGED CONSTANTS ONLY is off or DRAW MERGE is on (the
 * live switches: the menu, rtrig vscdelta= / merge=, DPL_VSC_DELTA=0, A/B ROW), as FIXED DT's refusals: at each frame start
 * and before every apply; the row's own apply then turns the switch off (ap_matdefer also refuses at once). Unsaved: nothing
 * to keep. The row is drawn grey and can't be set meanwhile (row_grey: build, change, the CROSS toggle). Off: one load. */
static void matdefer_refuse(void)
{
    static opt_t *o;
    static int ixed;
    if (!ixed) { ixed = 1; for (unsigned i = 0; i < NOPTS; ++i) if (g_opts[i].apply == ap_matdefer) o = &g_opts[i]; }
    if (!o || !o->v || !o->avail()) return;
    const char *why = matdefer_blocked();
    if (!why) return;
    MLOG("%s refused: %s\n", o->key, why);
    MLOG("%s = %d (was %d)\n", o->key, 0, o->v);
    o->v = 0;
    dpl_matdefer = 0;   /* R450 fix (review L2): the global too (ap_matdefer's own result), so the 5 s switch check that runs
                         * before opts_apply (dpl_menu_frame_start) sees row 0 and global 0, not a false [fail] */
}
/* R457 (port, 11-22): FAST SHADOWS acts only with SHADOWS FULL (k_shadow_l index 0): otherwise the row is drawn grey
 * with a NOT ACTIVE NOW help (the page draw), but unlike row_grey it can still be set and keeps its saved value. */
static int row_idle(const opt_t *o)
{
    if (o->apply == ap_roadstr) {                      /* GPU backend (12-22, gxm94): it scales ROAD REFLECTIONS; that ROW's value, as the menu shows it now */
        static const opt_t *rr;
        for (unsigned i = 0; !rr && i < NOPTS; ++i) if (g_opts[i].apply == ap_roadrefl) rr = &g_opts[i];
        return dpl_rain == 2 || (rr && rr->v == 0 && dpl_rain != 1);          /* gxm97: RAIN's ground uses it too; gxm100: SNOW's does not */
    }
    if (o->apply == ap_roadshine) return shine_dev();   /* gxm107 */
    if (o->apply == ap_hdmodels) return o->v && dpl_hd_state() < 0;   /* port (12-26) */
    if (o->apply == ap_hdpaint) return !(dpl_hdmodels & 1) || dpl_hd_state() < 0;   /* port (12-27): 1 = TK + HIS CAR, 3 = CAR ONLY */
    if (o->apply == ap_glowreal) return dpl_own_glow | dpl_own_blur;   /* gxm108 */
    if (o->apply == ap_wheelfx) return dpl_rain != 1 && dpl_rain != 2;      /* gxm100 */
    if (o->apply == ap_carmirror) return dpl_rain != 1;      /* gxm102 */
    if (o->apply == ap_snowlvl || o->apply == ap_snowday) return dpl_rain != 2;
    if (o->apply == ap_splashr) return dpl_rain != 1 || !dpl_wheel_fx;
    if (o->apply == ap_splashs) return dpl_rain != 2 || !dpl_wheel_fx;
    static const opt_t *sh;
    static int ixed;
    if (o->apply == ap_drdoor) return drdoor_idle();   /* port (12-14): the door needs SETUP FAST, DRAW SERIES VERIFY / ON, no DRAW MERGE, no SETTER TIMERS */
    if (o->apply == ap_drseries) return &dpl_draw_merge && dpl_draw_merge != 0;   /* port (12-11): gxm69 does nothing while DRAW MERGE is on */
    if (o->apply == ap_sertex) return !(&dpl_draw_series && dpl_draw_series > 0) || (&dpl_draw_merge && dpl_draw_merge != 0);   /* GPU backend (12-15, gxm80 rev 2): SERIES TEXTURE acts only inside DRAW SERIES */
    if (o->apply != ap_fastshadow && o->apply != ap_shadowdist && o->apply != ap_bldshadow && o->apply != ap_carshadow) return 0;   /* R458: + SHADOW DISTANCE (FAST SHADOWS is FULL); R459: + BUILDING / CAR SHADOWS */
    if (!ixed) { ixed = 1; for (unsigned i = 0; i < NOPTS; ++i) if (g_opts[i].apply == ap_shadows) sh = &g_opts[i]; }
    return sh && sh->v != 0;
}
static void opts_apply(void)
{
    static int first = 1;
    char done[900]; unsigned nd = 0; done[0] = 0;
    fixdt_refuse();   /* R443 (port, 11-15): FIXED DT: the boot's saved options, a menu change */
    matdefer_refuse();   /* R450 (port, 11-17): MATRICES ON RENDER THREAD needs vscdelta on and DRAW MERGE off */
    for (unsigned i = 0; i < NOPTS; ++i) {
        opt_t *o = &g_opts[i];
        if (!o->avail() || o->kind == K_INFO) continue;
        int changed = o->v != o->was;
        const int boot = first && o->v == o->dflt && !changed && !o->sync && boot_apply_row(o->key);
        if (o->v != g_start[i] || changed || o->sync || boot) o->apply(o->v, changed);
        if (boot && nd < sizeof done - 24) nd += (unsigned)snprintf(done + nd, sizeof done - nd, " %s=%d", o->key, o->v);
        o->was = o->v;
    }
    if (first && nd) MLOG("boot: applied at their defaults:%s\n", done);
    if (first && &dpl_matdefer && !matdefer_gpu())   /* R450 fix (review M1): the one boot line */
        MLOG("matdefer: MATRICES ON RENDER THREAD hidden: this build's renderer has no N14 half (dpl_render_n14 %s): every matrix "
             "token is evaluated in place\n", &dpl_render_n14 ? "0" : "absent");
    first = 0;
    tw_apply();
    shine_apply();                            /* gxm107 */
}
/* E2 (R428): A/B ROW's flips, at the frame boundary before the change lines and opts_apply, so a flip is a menu change
 * (its "[menu] key = N (was M)" line, then the row's apply with changed = 1). Never with the menu open (it runs between
 * frames). Only play counts towards a leg: frames the renderer calls GAME (not a menu, the pause menu or a load), at most
 * 1 s a frame, the port menu's own time never. The row changed in the menu: its new value is leg A from then on. A/B ROW
 * off or another row: the row back to leg A first. options_save writes leg A for the row, so a reboot starts there. Off:
 * two loads a frame; on: one clock read a frame, in both legs. */
static struct { int row; opt_t *o; int a, b, cur; unsigned flips; uint64_t last_us, play_us; } g_ab;
static int g_ab_fixdt_said;                    /* R443 (port, 11-15): FIXED DT's hold line said (since this arm, or FIXED DT on) */
static int ab_period_s(void) { return k_abper_s[(unsigned)dpl_menu_ab_per < sizeof k_abper_s / sizeof k_abper_s[0] ? dpl_menu_ab_per : 2]; }
static void ab_arm(opt_t *o, unsigned k)
{
    g_ab.o = o; g_ab.a = g_ab.cur = o->v; g_ab.b = o->v != k_ab[k].alt ? k_ab[k].alt : k_ab[k].base;
    g_ab.flips = 0; g_ab.last_us = 0; g_ab.play_us = 0;
    g_ab_fixdt_said = 0;                         /* R443 (port, 11-15): a new arm under FIXED DT says the hold again */
    MLOG("a/b: %s between %d and %d, %d s of play a leg (A/B ROW)\n", o->key, g_ab.a, g_ab.b, ab_period_s());
}
/* Port (11-27, the coordinator's rule for VEHICLES OWN CORE): a k_ab row that FIXED DT refuses (its key in k_fixdt_refused
 * with a leg value >= 'from') never alternates under FIXED DT: both legs would be the refused value and the A/B would
 * read as two identical arms. It refuses to start (one line, A/B ROW OFF) and, if FIXED DT is on while it runs, it ends
 * (one line, the row back to leg A, A/B ROW OFF): VOID legs, never a silent hold. Other rows keep R443's hold. */
static int ab_fixdt_refused(unsigned k)
{
    if (k >= sizeof k_ab / sizeof k_ab[0]) return 0;
    for (unsigned r = 0; r < FIXDT_NR; ++r)
        if (!strcmp(k_fixdt_refused[r].key, k_ab[k].key) && (k_ab[k].alt >= k_fixdt_refused[r].from || k_ab[k].base >= k_fixdt_refused[r].from))
            return 1;
    return 0;
}
static void ab_row_off(void)                  /* A/B ROW back to OFF from inside the engine (the row's opt too, or it re-arms) */
{
    for (unsigned i = 0; i < NOPTS; ++i) if (!strcmp(g_opts[i].key, "abrow")) { g_opts[i].v = 0; break; }
    dpl_menu_ab_row = 0;
    g_ab.row = 0;
}
static opt_t *ab_frame(int menu_ran)           /* the row whose value it changed (logged and applied as a menu change), or NULL */
{
    if (!dpl_menu_ab_row && !g_ab.row) return NULL;
    opt_t *flip = NULL;
    if (dpl_menu_ab_row != g_ab.row) {           /* A/B ROW changed (applied the frame after the menu closed) */
        if (g_ab.o) {
            if (g_ab.o->v != g_ab.a) { g_ab.o->v = g_ab.a; flip = g_ab.o; }
            MLOG("a/b: %s back to %d after %u flips\n", g_ab.o->key, g_ab.a, g_ab.flips);
            g_ab.o = NULL;
        }
        g_ab.row = dpl_menu_ab_row;
        if (g_ab.row) {
            const unsigned k = (unsigned)g_ab.row - 1u;
            opt_t *o = NULL;
            if (k < sizeof k_ab / sizeof k_ab[0])
                for (unsigned i = 0; i < NOPTS; ++i) if (!strcmp(g_opts[i].key, k_ab[k].key)) { o = &g_opts[i]; break; }
            if (!o || !o->avail())
                MLOG("[fail] a/b: A/B ROW %d (%s) is not offered now (not in this build, or not ready): nothing alternates\n", g_ab.row,
                     k < sizeof k_ab / sizeof k_ab[0] ? k_ab[k].key : "?");
            else if (xk_fixdt_on() && ab_fixdt_refused(k)) {   /* Port (11-27): see ab_fixdt_refused */
                MLOG("[fail] a/b: A/B ROW %d (%s) refused: FIXED DT (REPLAY) is on and the row's values depend on timing: A/B ROW back to OFF\n",
                     g_ab.row, k_ab[k].key);
                ab_row_off();
            }
            else ab_arm(o, k);
        }
        return flip;
    }
    opt_t *const o = g_ab.o;
    if (!o) return NULL;
    if (o->v != g_ab.cur) {                      /* changed in the menu */
        MLOG("a/b: %s set to %d in the menu: the legs start again from it\n", o->key, o->v);
        ab_arm(o, (unsigned)g_ab.row - 1u);
        return NULL;
    }
    if (xk_fixdt_on()) {                         /* R443 (port, 11-15): FIXED DT: a flip on wall play time lands at another
                                                  * iteration in each replay, so the row is held at leg A (back there as a
                                                  * flip: logged and applied like one); the legs count from 0 after FIXED DT */
        if (ab_fixdt_refused((unsigned)g_ab.row - 1u)) {   /* Port (11-27): a refused row ends here (its legs from now VOID) */
            MLOG("[fail] a/b: %s: FIXED DT (REPLAY) is on after %u flips: the row ends here, %s back to %d, A/B ROW OFF (legs from here VOID)\n",
                 o->key, g_ab.flips, o->key, g_ab.a);
            opt_t *const back = o->v != g_ab.a ? o : NULL;
            o->v = g_ab.cur = g_ab.a;
            g_ab.o = NULL;
            ab_row_off();
            return back;
        }
        if (!g_ab_fixdt_said) { g_ab_fixdt_said = 1; xk_os_log("[fixdt] a/b: A/B ROW held at leg A while FIXED DT is on\n"); }
        g_ab.last_us = 0; g_ab.play_us = 0;
        if (o->v == g_ab.a) return NULL;
        o->v = g_ab.cur = g_ab.a;
        return o;
    }
    g_ab_fixdt_said = 0;
    const uint64_t now = sceKernelGetProcessTimeWide();
    const int play = !menu_ran && dpl_render_get(DPL_RS_FRAME) == 0;   /* a flip only in play too (A/B PERIOD made shorter) */
    if (g_ab.last_us && play) {
        const uint64_t dt = now - g_ab.last_us;
        g_ab.play_us += dt < 1000000u ? dt : 1000000u;
    }
    g_ab.last_us = now;
    if (!play || g_ab.play_us < (uint64_t)ab_period_s() * 1000000u) return NULL;
    g_ab.play_us = 0;
    g_ab.cur = g_ab.cur == g_ab.a ? g_ab.b : g_ab.a;
    o->v = g_ab.cur;
    ++g_ab.flips;
    return o;
}

/* R445 (port, 11-16): options.txt holds every saved row's value, its defaults too, so a default changed in a later eboot was
 * still overridden by the old default an earlier eboot had saved (BOX SKIP CALLS: default ON since 11-16, the user's file
 * says 0). The file's "optsver=N" = how many entries of k_dflt_moves it already knows (no line: 0). At load, each move the
 * file predates (index >= N) whose saved value is the old default takes the row's new default instead, with a line; a value
 * the user set to something else stays. Saved files carry OPTS_VER from then on, so a value set after the move is kept.
 * APPEND ONLY (an entry's index is its version): never reorder or remove one. */
static const struct { const char *key; int16_t old_dflt; const char *why; } k_dflt_moves[] = {
    { "boxskip", 0, "11-16, R444 replays: exact, crossing -1.95 ms a frame" },
    { "freuse", 0, "11-16, R444 t5: render -0.78 ms a frame, exact" },
    { "reclidx", 0, "11-21, R452-OFF B6: region -2.77 us a draw, frame -0.70 ms, verify 0 of 1.29 M draws" },
    { "night4000", 1, "11-26, E7 night A/B (vehjob 1): LOSS at core-1-bound settings, fps -0.69 place-matched; join -3.8 ms" },
    { "sortregion", 0, "11-30 PO-5e, the LAYOUT build: core 0 -2.12 ms a frame at FULL OFF (EV1 L2 / M10), exact (M4 G5 11-30); its A/B in the batch sitting" },
    { "vjspan", 0, "12-14, ADD69: it won its line or ran clean" },
    { "drseries", 0, "12-14, ADD69: it won its line or ran clean" },
    { "inwalk", 0, "12-14, ADD69: it won its line or ran clean" },
    { "sincos", 0, "12-14, ADD69: it won its line or ran clean" },
    { "water", 0, "12-14, ADD83: exact, core 0 -3.4 ms a frame at the river" },
    { "meshnat", 0, "12-14, ADD83 / ADD88: exact, ran clean on the Vita" },
    { "partnat", 0, "12-14, ADD83 / ADD88: exact, ran clean on the Vita" },
    { "sndidle", 0, "12-14, ADD83 / ADD88: exact, ran clean on the Vita" },
    { "matprodn", 0, "12-14, ADD83 / ADD88: exact, ran clean on the Vita" },
    { "drdoor", 0, "12-15, ADD96 BA2: exact, ran clean on the Vita in the second start of the 12-15 sitting" },
    { "setupfast", 0, "12-15, ADD96 BA2: exact, ran clean on the Vita in the second start of the 12-15 sitting" },
    { "memrows", 0, "12-15, ADD96 BA2: exact, ran clean on the Vita in the second start of the 12-15 sitting" },
    { "sortearly", 0, "12-15, ADD96 BA2: exact, ran clean on the Vita in the second start of the 12-15 sitting" },
    { "rblist", 0, "12-15, ADD96 BA2: exact, ran clean on the Vita in the second start of the 12-15 sitting" },
    { "copyearly", 0, "12-15, ADD96 BA2: exact, ran clean on the Vita in the second start of the 12-15 sitting" },
    { "flaretest", 0, "12-15, ADD96 BA40: the user wants the sun / moon glow on by default (NOT EXACT: the glow is the game's own)" },
    { "vjc1", 100, "12-16, ADD96 BA155: M4 paired read, far spot +2.10 fps (sd 0.07)" },
    { "k0memo", 0, "12-17, ADD96 BA187: exact on the Vita (0 fails, 99 % hits), core 1 -1.67 ms a frame at the far spot" },
    { "dpmenus", 1, "12-18, ADD96 BA295 (the user): at AS SET ABOVE: auto shop 12.0 -> ~20 fps with a car on show, 17.7 -> ~22 with the menu over the shop; pause menu at its 30 cap; driving 30" },
    { "keysnat", 0, "12-21, ADD96 BA323: exact, ran clean on the Vita; default ON without an A/B" },
    { "dsfast", 0, "12-21, ADD96 BA323: same sound, ran clean on the Vita; default ON without an A/B" },
    { "animnat", 0, "12-21, ADD96 BA323: exact, ran clean on the Vita; default ON without an A/B" },
    { "pathpt", 0, "12-21, ADD96 BA323: exact, ran clean on the Vita; default ON without an A/B" },
    { "snowlvl", 2, "12-24, ADD96 BA417: the user picked LIGHT on the Vita; also the cheapest level" },
    { "splashr", 1, "12-24, ADD96 BA417: the user picked A FEW for the rain" },
    { "ownblur", 0, "12-24, gxm109: the user wants SPEED BLUR on by default" },
    { "traffic", 1, "12-24, release 0.9: the user's own setting is the default" },
    { "peds", 1, "12-24, release 0.9: the user's own setting is the default" },
    { "fastshadow", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "lowlodhigh", 1, "12-24, release 0.9: the user's own setting is the default" },
    { "logfile", 1, "12-24, release 0.9: the user's own setting is the default" },
    { "logahead", 1, "12-24, release 0.9: the user's own setting is the default" },
    { "menufps", 60, "12-24, release 0.9: the user's own setting is the default" },
    { "vsremap", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "roadstr", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "psfast", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "sertex", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "vehnative", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "night4000", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "bdrefbox", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "fastcopy", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "carvtyped", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "dqpin", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "fastpages", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "holeskip", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "vehjob", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "vehjobdraws", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "vjparts", 1, "12-24, release 0.9: the user's own setting is the default" },
    { "lcsplit", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "lcpriv", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "vjlate", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "litter", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "partcull", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "debris", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "bigcache", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "tick60", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "realtime", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "props0n", 3, "12-24, release 0.9: the user's own setting is the default" },
    { "props0t", 3, "12-24, release 0.9: the user's own setting is the default" },
    { "farfrom", 1, "12-24, release 0.9: the user's own setting is the default" },
    { "nearfull", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "walkgate", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "cop60eval", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "fx60", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "road", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "emitnat", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "groundnat", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "carsearch", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "contsnd", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "pairsnat", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "wssplit", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "camlosn", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "g22", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "e9", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "d2f00", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "bd210", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "vccdram", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "osd", 1, "12-24, release 0.9: the user's own setting is the default" },
    { "roadshine", 0, "12-24, release 0.9: the user's own setting is the default" },
    { "shaderboot", 0, "12-26, players' wish: a new version's first start makes the shaders on a loading screen" },   /* its place (85) is in vita/dpl_settings.c, MOVED_SHADERBOOT */
    { "glowreal", 1, "12-26, the user: SPEED BLUR (ours) OFF is to mean no blur; an old SPEED BLUR here brought the game's own back (BA482)" },
};
enum { OPTS_VER = (int)(sizeof k_dflt_moves / sizeof k_dflt_moves[0]) };
/* R445 (port, 11-16; coordinator): the boot line of the saved rows that are off their defaults, so a forgotten saved test
 * value (a 1 ms TEST SPIN, a row left off by an A/B) shows in every log: "[options] off default (N): key v (default d), ..." */
static unsigned g_opts_got;                      /* R446: options_load's count, for the [options] line */
static void options_off_default_line(unsigned saved)
{
    static char buf[4096];
    unsigned o = 0, n = 0, shown = 0, nb = 0;
    buf[0] = 0;
    for (unsigned i = 0; i < NOPTS; ++i) {
        const opt_t *p = &g_opts[i];
        if (p->kind == K_INFO || p->v == p->dflt) continue;   /* R446: unsaved rows too: only a boot start puts one off its default here */
        const int boot = opt_unsaved(p->key);
        if (o < sizeof buf - 64) { o += (unsigned)snprintf(buf + o, sizeof buf - o, "%s%s %d (default %d%s)", n ? ", " : "", p->key, p->v, p->dflt,
                                                           boot ? ", this boot only" : ""); ++shown; }
        ++n; nb += (unsigned)boot;
    }
    if (!n) { xk_os_log("[options] all %u saved settings at their defaults\n", saved); return; }
    xk_os_log("[options] off default (%u: %u of %u saved settings, %u from the boot start)%s:\n", n, n - nb, saved, nb,
              shown < n ? ", the list cut (see its end)" : "");
    for (unsigned a = 0; a < o; ) {             /* lines of ~200 characters, cut after a ", " */
        unsigned e = a + 200u < o ? a + 200u : o;
        while (e < o && !(buf[e - 2] == ',' && buf[e - 1] == ' ')) ++e;
        xk_os_log("[options]   %.*s\n", (int)(e - a), buf + a);
        a = e;
    }
    if (shown < n) xk_os_log("[options]   (list cut after %u of %u: the line buffer is full)\n", shown, n);   /* coordinator 11-16 */
}
static void options_load(void)
{
    opts_defaults();
    static char buf[8192];                       /* R445: 4096 -> 8192 (~3 KB in R444, 259 saved rows) */
    int err = 0;                                 /* ideas_1129 SAFE SAVE (rev 2): options.txt, 0 bytes too; unreadable: its .bak; missing: its .tmp */
    int n = dpl_safe_read(OPTIONS_FILE, buf, sizeof buf, NULL, &err);
    if (n < 0) { MLOG("no %s: defaults\n", OPTIONS_FILE); return; }
    if (n <= 0) { MLOG("[fail] options: reading %s returned 0x%08X: defaults this boot\n", OPTIONS_FILE, (unsigned)err); return; }   /* err: the sce error (rev 2, F9), 0 = an empty file */
    if (n == (int)sizeof buf - 1) MLOG("[fail] options: %s fills the read buffer (%d bytes): the settings after that were not read\n", OPTIONS_FILE, n);
    buf[n] = 0;
    unsigned got = 0, unk = 0, uo = 0;           /* unk (port, 12-12): lines of the file whose key has no row here; ut names them */
    char ut[200] = "";
    long file_ver = 0;
    int movie_old = 0;                           /* port (12-26): WEATHER = MOVIE LIGHT (3) of R493 / R494: now the row MOVIE LIGHT */
    for (char *line = strtok(buf, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        long v = strtol(eq + 1, NULL, 10);
        if (!strcmp(line, "optsver")) { file_ver = v; continue; }   /* R445: the default moves this file knows */
        if (v == 3 && !strcmp(line, "rain")) { v = 0; movie_old = 1; }
        if (!strncmp(line, "tweak.", 6)) {
            unsigned i = (unsigned)atoi(line + 6);
            if (i < TW_N) { g_tw_val[i] = (uint32_t)v; g_tw_set[i] = 1; got++; }
            continue;
        }
        for (unsigned i = 0; i < NOPTS; ++i)
            if (!strcmp(line, g_opts[i].key) && !opt_unsaved(g_opts[i].key)) {   /* an older file may still hold one */
                if (v < g_opts[i].min) v = g_opts[i].min;
                if (v > g_opts[i].max) v = g_opts[i].max;
                g_opts[i].v = (int)v; got++;
            }
        unsigned r = 0;
        while (r < NOPTS && strcmp(line, g_opts[r].key)) ++r;
        if (r == NOPTS) { ++unk; if (uo < sizeof ut) uo += (unsigned)snprintf(ut + uo, sizeof ut - uo, "%s%s=%ld", uo ? ", " : "", line, v); }
    }
    if (movie_old)
        for (unsigned i = 0; i < NOPTS; ++i) if (!strcmp(g_opts[i].key, "movielight")) { g_opts[i].v = 1; xk_os_log("[options] rain: the saved WEATHER = MOVIE LIGHT is now the row MOVIE LIGHT = ON\n"); }
    MLOG("%s: %u settings\n", OPTIONS_FILE, got);
    if (unk) MLOG("options: %u saved setting%s without a row in this version, not used, gone at the next save: %s%s\n", unk, unk > 1 ? "s" : "", ut, uo >= sizeof ut ? " .." : "");
    for (long k = file_ver < 0 ? 0 : file_ver; k < OPTS_VER; ++k)   /* R445: the default moves this file predates */
        for (unsigned i = 0; i < NOPTS; ++i)
            if (!strcmp(g_opts[i].key, k_dflt_moves[k].key) && g_opts[i].v == k_dflt_moves[k].old_dflt && g_opts[i].dflt != k_dflt_moves[k].old_dflt) {
                xk_os_log("[options] %s: the saved %d was its old default; now the new default %d (%s)\n", g_opts[i].key, g_opts[i].v,
                          g_opts[i].dflt, k_dflt_moves[k].why);
                g_opts[i].v = g_opts[i].dflt;
            }
    g_opts_got = got;                            /* R446: the [options] line comes after the boot starts' fix pass (dpl_menu_frame) */
}
static int options_save(void)                   /* ideas_1129 SAFE SAVE: 1 saved, 0 not (its [fail] line says why) */
{
    static char buf[8192];                       /* R445: 4096 -> 8192, as options_load's */
    unsigned o = 0;
    o += (unsigned)snprintf(buf + o, sizeof buf - o, "# DPL Vita options (the in-game menu: SELECT + CIRCLE)\n");
    o += (unsigned)snprintf(buf + o, sizeof buf - o, "optsver=%d\n", OPTS_VER);   /* R445: the default moves known (k_dflt_moves) */
    for (unsigned i = 0; i < NOPTS && o < sizeof buf - 64; ++i)
        if (g_opts[i].kind != K_INFO && !opt_unsaved(g_opts[i].key))   /* E2: A/B ROW's row as leg A, its value before the flips */
            o += (unsigned)snprintf(buf + o, sizeof buf - o, "%s=%d\n", g_opts[i].key, &g_opts[i] == g_ab.o ? g_ab.a :
                                    /* B3 (v2, MENU-1): OVERLAP WINDOW's TO THE HAND-OFF / HAND-OFF VERIFY are saved as 0 - an older eboot
                                     * clamps 2 / 3 to FRAME ONLY, and an unscreened experiment does not re-arm at boot */
                                    !strcmp(g_opts[i].key, "overlap") && g_opts[i].v >= 2 ? 0 : fixdt_saved_v(&g_opts[i]));   /* R443 (port, 11-15): FIXED DT's refused rows as before */
    for (unsigned i = 0; i < TW_N && o < sizeof buf - 64; ++i)
        if (g_tw_set[i]) o += (unsigned)snprintf(buf + o, sizeof buf - o, "tweak.%u=%d\n", i, (int)g_tw_val[i]);
    if (o >= sizeof buf - 64) MLOG("[fail] options: the save buffer is full (%u bytes): the last settings were not written\n", o);   /* R445 */
    const uint64_t t0 = sceKernelGetProcessTimeWide();   /* ideas_1129 SAFE SAVE: .tmp written, synced, checked, then renamed */
    if (!dpl_safe_write(OPTIONS_FILE, buf, o)) return 0;   /* a [fail] line says why; options.txt keeps the last good save */
    MLOG("saved %s (%u bytes, %u us)\n", OPTIONS_FILE, o, (unsigned)(sceKernelGetProcessTimeWide() - t0));   /* the Port's tools match "saved ux0:..." */
    return 1;
}

/* ---- the pad ----------------------------------------------------------------------------------------- */
static int g_open_req, g_release_wait, g_corner_was;
static uint64_t g_sel_t;
int dpl_menu_pad(unsigned *b, int corner)
{
    uint64_t now = sceKernelGetProcessTimeWide();
    int tap = corner && !g_corner_was;
    g_corner_was = corner;
    if (g_release_wait) {                     /* after the menu: nothing for the game until everything is let go */
        if ((*b & 0xFFFFu) || corner) return 1;   /* the buttons (above 0xFFFF: headphones, volume, ...) */
        g_release_wait = 0;
    }
    if (g_open_req) return 1;
    if (dpl_menu_access == 1) tap = 0;
    if (dpl_menu_access >= 2) return g_fc_want && have_freecam();   /* r329: the menu off (FREE CAMERA keeps the pad) */
    if ((*b & (SCE_CTRL_SELECT | SCE_CTRL_CIRCLE)) == (SCE_CTRL_SELECT | SCE_CTRL_CIRCLE) || tap) { g_open_req = 1; return 1; }
    {   /* r357: SELECT + SQUARE - a memory snapshot (DPLSNAP1, the rtrig snapshot=1) at the next present, for the decomp
         * fixtures (coordinator 10-29: a street with live effects); one per press, the pad held neutral meanwhile */
        extern void dpl_render_snapshot_request(void) __attribute__((weak));
        static int was;
        const int now_sq = (*b & (SCE_CTRL_SELECT | SCE_CTRL_SQUARE)) == (SCE_CTRL_SELECT | SCE_CTRL_SQUARE);
        if (now_sq && !was && dpl_render_snapshot_request) { MLOG("snapshot requested (SELECT + SQUARE)\n"); dpl_render_snapshot_request(); }
        was = now_sq;
        if (now_sq) return 1;
    }
    {   /* R445 (port, 11-16; GPU gxm38): SELECT + TRIANGLE - a draw census of the next frame with its screenshot
         * (ux0:data/DPLVita/census_<k>.txt + .bmp, never over an older one; dpl_render_census_request, dpl_render_vgl.c), for
         * a capture at speed without a PC (rtrig.txt can't change mid-run); one per press, the pad held neutral meanwhile */
        extern void dpl_render_census_request(int shot) __attribute__((weak));
        static int was;
        const int now_tr = (*b & (SCE_CTRL_SELECT | SCE_CTRL_TRIANGLE)) == (SCE_CTRL_SELECT | SCE_CTRL_TRIANGLE);
        if (now_tr && !was && dpl_render_census_request) { MLOG("census requested (SELECT + TRIANGLE)\n"); dpl_render_census_request(1); }
        was = now_tr;
        if (now_tr) return 1;
    }
    if (g_fc_want && have_freecam()) return 1;    /* FREE CAMERA: the pad flies the camera (freecam_frame), the car gets nothing */
    if (*b & SCE_CTRL_SELECT) {               /* SELECT alone: kept from the game for 120 ms in case CIRCLE follows */
        if (!g_sel_t) g_sel_t = now ? now : 1;
        if (now - g_sel_t < 120000) *b &= ~(unsigned)SCE_CTRL_SELECT;
    } else g_sel_t = 0;
    return 0;
}

/* ---- the menu ----------------------------------------------------------------------------------------- */
static dpl_text_item g_items[72];
static unsigned g_nitems;
static int g_page, g_cur[PG_N], g_top_dev;
static void item(int x, int y, int scale, int colour, const char *fmt, ...) __attribute__((format(printf, 5, 6)));
static void item(int x, int y, int scale, int colour, const char *fmt, ...)
{
    if (g_nitems >= sizeof g_items / sizeof g_items[0]) return;
    dpl_text_item *t = &g_items[g_nitems++];
    t->x = (int16_t)x; t->y = (int16_t)y; t->scale = (uint8_t)scale; t->colour = (uint8_t)colour;
    va_list ap; va_start(ap, fmt); vsnprintf(t->text, sizeof t->text, fmt, ap); va_end(ap);
    for (char *c = t->text; *c; ++c) if (*c >= 'a' && *c <= 'z') *c = (char)(*c - 32);
}
/* r381: the DEBUG page's groups, in order ("=" a header, the rest rows' keys). A row this list does not name still shows,
 * under OTHER; a header with no row in this build does not show. Saved options go by key: the order changes nothing else. */
static const char *const k_dbg_groups[] = {
    "=CAMERA",
    "=VEHICLES", "vehjob", "vehjobdraws", "vehjobts", "vehjobw", "vjparts", "vjfsplit", "vjwalks",
                 "vjbal", "vjc1", "vjsteal", "vjhsteal", "vjgs", "t21lh", "vjser", "vjpa", "vjpw", "vjspan", "vjlate", "vjfs", "vjshop", "lcsplit", "lcpriv", "nearjob", "vehpar", "vehparjobs",
    "=PEDESTRIANS, PLAYER, AI", "upd14split", "agentspar", "m7lag", "m7core", "m7learn", "m7early", "m7timers",
                 "m7keep", "m7quiet", "aiprio",
    "=PHYSICS AND WORLD", "chaselog", "physlag", "physlagw", "entitypar", "bd780t",
                 "m6ground", "m6verify", "m6s1at", "m6pure", "m6step", "m6worker", "cullsplit",
    "=SKY AND EFFECTS", "f4sky", "f4worker", "fxhook", "littert", "debrist", "groupg", "groupgw",
    "=DRAW RECORDS", "partk", "boundsdrop", "bdwdtime", "bdrefbox", "raddsplit", "recfast", "drawmerge", "rqwake", "reclate", "reclidx", "rgfp", "matdefer", "vcdigest", "sortregion", "sortearly",
    "=GPU AND SHADERS", "vcstream", "k0memo", "vchashpf", "vccdram", "ringcdram", "vcquiet", "texskip", "pscdedup", "pscskip", "shasync", "xglnolock", "zclip", "vpexact", "vpreset", "vsfix", "updefer",
                
    "=DRAW PASS OFFLOAD", "rebasert", "rbfast", "holeskip", "rblist", "copyearly", "arenacopy", "arenaskip", "viewrebase", "staging", "upranges", "upincr", "snapall", "afterframe", "postpos",
                 "viewswap", "remaplag",
    "=PARAMS", "paramsplit",
    "=JOBS AND CALLS", "jobspin", "gospin", "wprio", "rgprio", "mixcore", "dqpin", "audiolw", "fastmix", "fastpages", "jobbench",
    "=PROFILING AND TOOLS", "abrow", "abper", "crashh", "crashtest", "freezetest", "pmu", "hitch", "vmprof", "gxmprof", "gxmown", "fixdt", "drawnoclk", "auxmark", "arena1mb", "mmuwatch", "mmuimage", "mmustack", "padhold", "padrec", "padplay", "padinject", "testspin", "heaplock", "heapnow", "cowbench",
                 "thrinfo",   /* R443 (port, 11-15): THREAD DETAIL */
};
/* port (12-24, the user): the SPECIAL page - what we made ourselves. As above: a row of that page this list does not name shows under OTHER */
static const char *const k_spec_groups[] = {
    "=WEATHER AND ROADS", "rain", "snowlvl", "snowday", "wheelfx", "splashr", "splashs", "carmirror", "roadrefl", "roadstr",
    "=LOOK", "movielight", "saturation", "nightlight", "hdmodels", "hdpaint", "carenv", "ownglow", "ownblur", "roadshine", "timeofday", "worldlight", "flatlight", "fastshadow", "lowlodhigh", "vitabtn",
    "=PROTOTYPE", "music", "videos", "dialog",
    "=CAR SPAWNER", "spawn", "spawnmission", "spawnground", "spawnactor", "spawnenter", "enterlog", "despawn", "startcar",
    "=CHARACTER", "character", "charnow",
    "=FREE CAMERA AND ERA", "freecam", "fclook", "warp", "eranow", "era", "erasave",
};
/* port (12-24, the user): the NATIVE & DECOMP page (FULL only) - the rows that choose between the game's own code and our version of it, hand-written or decompiled */
static const char *const k_nat_groups[] = {
    "=NATIVE: CARS, PEOPLE, ROADS", "vjhand", "carhand", "vehnative", "road", "carsearch", "pathpt", "pathnat", "groundnat", "keysnat", "animnat", "posenat",
    "=NATIVE: PHYSICS AND PROPS", "pairsnat", "solvnat", "boxnat", "motnat", "box99370",
    "=NATIVE: WATER, SKY, EFFECTS", "water", "meshnat", "partnat", "emitnat", "sprnat", "fxglow", "ringclr", "raynat",
    "=NATIVE: DRAWING", "viewrec", "occnat", "cullall", "cullnative", "cullnative1", "raddnative", "raddcomp", "night4000", "sortnative", "sort2a", "memrows", "mrproj", "mrinst", "matswitch", "paramsnative", "drwrap", "drbegin",
    "=NATIVE: SOUND, INPUT, HUD, MATHS", "sndnat", "sndidle", "dsfast", "contsnd", "inwalk", "hudev", "sincos", "matprodn",
    "=DECOMP: TYPED CODE", "camtyped", "camupd", "carvtyped", "pedtyped", "plytyped", "sweeptyped", "raytyped", "skytyped", "fxt", "g22", "e9", "d2f00", "bd210", "qvtyped", "hqtyped", "oityped",
    "=DECOMP: SHORTER CALLS", "paramsdirect", "paramsfused", "paramsviews", "commitview", "vscstore", "blockfast", "physdv", "querydv", "icall", "rowcache", "fastcopy",
    "=DECOMP: LESS WORK, SAME RESULT", "physmemo", "boxmemo", "boxreject", "boxskip", "piecefirst", "spawnhoist", "setupfast", "par",
    "=DECOMP: TIMERS", "timers", "camtime", "camutime", "carvtime", "pedfart", "plytime", "skytime", "fxtt", "g22time", "e9time", "bd210time", "qvtime", "hqtime", "oitime",
};
enum { DBG_HEADS = 16, NLIST = NOPTS + DBG_HEADS };
static unsigned page_opts(int page, opt_t **out)
{
    unsigned n = 0;
    const char *const *const grp = page == PG_DBG ? k_dbg_groups : page == PG_NAT ? k_nat_groups : k_spec_groups;
    const unsigned ngrp = page == PG_DBG ? sizeof k_dbg_groups / sizeof k_dbg_groups[0] : page == PG_NAT ? sizeof k_nat_groups / sizeof k_nat_groups[0] : sizeof k_spec_groups / sizeof k_spec_groups[0];
    if (page != PG_DBG && page != PG_SPEC && page != PG_NAT) {
        for (unsigned i = 0; i < NOPTS; ++i) if (g_opts[i].page == page && g_opts[i].avail()) out[n++] = &g_opts[i];
        return n;
    }
    static opt_t heads[DBG_HEADS];
    static uint8_t used[NOPTS];
    memset(used, 0, sizeof used);
    unsigned nh = 0;
    const char *pending = NULL;
    for (unsigned g = 0; g < ngrp; ++g) {
        const char *k = grp[g];
        if (k[0] == '=') { pending = k + 1; continue; }
        for (unsigned i = 0; i < NOPTS; ++i) {
            if (g_opts[i].page != page || used[i] || strcmp(g_opts[i].key, k) || !g_opts[i].avail()) continue;
            if (pending && nh < DBG_HEADS - 1) { heads[nh].kind = K_HEAD; heads[nh].name = pending; heads[nh].help = ""; out[n++] = &heads[nh++]; }
            pending = NULL;
            used[i] = 1;
            out[n++] = &g_opts[i];
            break;
        }
    }
    pending = "OTHER";
    for (unsigned i = 0; i < NOPTS; ++i) {
        if (g_opts[i].page != page || used[i] || !g_opts[i].avail()) continue;
        if (pending) { heads[nh].kind = K_HEAD; heads[nh].name = pending; heads[nh].help = ""; out[n++] = &heads[nh++]; pending = NULL; }
        out[n++] = &g_opts[i];
    }
    return n;
}
static void value_text(const opt_t *o, char *s, unsigned cap)
{
    if (o->kind == K_HEAD) s[0] = 0;
    else if (o->kind == K_INFO) { int i = o->info ? o->info() : 0; snprintf(s, cap, "%s", o->labels[i < o->min ? o->min : i > o->max ? o->max : i]); }
    else if (o->kind == K_BOOL) snprintf(s, cap, "%s", o->v ? "ON" : "OFF");
    else if (o->kind == K_CHOICE) snprintf(s, cap, "%s", o->labels[o->v - o->min]);
    else snprintf(s, cap, "%d", o->v);
}
#define DPL_RELEASE "0.9.1"          /* port (12-24, the user): beside the menu's title */
#define X0 40
#define X1 920                      /* the right edge of the title's and the last line's right half */
#define ROWS_Y 86
#define ROW 20
#define ROWS 17
/* r392 (the user, 11-03): the menu in the game's font, as SPECIAL CONFIGURATIONS (dpl_render_ui_show's items, ux0:data/DPLVita/font). Without
 * its files, or if the renderer can't, the port's 8 px font as before. */
#define MENU_PX(i, scale) ((i) <= 1 ? 30 : (scale) >= 2 ? 24 : 18)   /* px a line: the title and the release (the first two items), the rows, the small text */
#define HELP_W 880
static int g_menu_font;
static dpl_ui_item g_ui[sizeof g_items / sizeof g_items[0] + 2];
static char g_help_ui[320];
static int g_help_at = -1;                    /* the help's item: its text is g_help_ui, whole and wrapped (an item holds 79 characters) */
static void help_wrap(const char *help)
{
    const float sc = MENU_PX(2, 1) / 28.0f;
    size_t k = 0, line = 0;
    for (const char *p = help; *p && k + 2 < sizeof g_help_ui; ) {
        const char *e = p;
        while (*e && *e != ' ') ++e;
        const size_t word = (size_t)(e - p);
        if (k + word + 3 >= sizeof g_help_ui) break;
        const size_t at = k;
        for (size_t i = 0; i < word; ++i) g_help_ui[k++] = p[i] >= 'a' && p[i] <= 'z' ? (char)(p[i] - 32) : p[i];
        g_help_ui[k] = 0;
        if (dpl_render_text_width(g_help_ui + line, 1, sc) > HELP_W && at > line) { g_help_ui[at - 1] = '\n'; line = at; }
        p = e;
        if (*p == ' ') { g_help_ui[k++] = ' '; ++p; }
    }
    g_help_ui[k] = 0;
}
static unsigned menu_ui_build(void)
{
    static const uint32_t k_rgba[DPL_TXT_COLOURS] = { 0xFFFFFFFFu, 0xFFD933FFu, 0x73D9FFFFu, 0x999999FFu, 0x66FF66FFu, 0xFF6666FFu, 0xFF9933FFu };
    unsigned k = 0;
    memset(&g_ui[k], 0, sizeof g_ui[k]);
    g_ui[k].x = 24; g_ui[k].y = 10; g_ui[k].w = 912; g_ui[k].h = 526; g_ui[k].rgba = 0x000000C7u;   /* the dark panel */
    ++k;
    for (unsigned i = 0; i < g_nitems; ++i, ++k) {
        const dpl_text_item *t = &g_items[i];
        const int px = MENU_PX(i, t->scale);
        memset(&g_ui[k], 0, sizeof g_ui[k]);
        g_ui[k].kind = 2; g_ui[k].font = 1; g_ui[k].x = t->x; g_ui[k].y = (int16_t)(t->y - px / 4);   /* the font's glyphs start about a quarter down the line */
        g_ui[k].rgba = k_rgba[t->colour < DPL_TXT_COLOURS ? t->colour : 0]; g_ui[k].scale = (float)px / 28.0f;
        g_ui[k].text = (int)i == g_help_at ? g_help_ui : t->text;
    }
    memset(&g_ui[k], 0, sizeof g_ui[k]);
    g_ui[k].x = X0; g_ui[k].y = 508; g_ui[k].w = X1 - X0; g_ui[k].h = 1; g_ui[k].rgba = 0x999999FFu;   /* the line over the last row */
    return k + 1;
}
static void item_right(int y, int scale, int colour, const char *text)   /* ends at X1, in either font */
{
    item(X1 - (g_menu_font ? dpl_render_text_width(text, 1, MENU_PX(g_nitems, scale) / 28.0f) : (int)strlen(text) * 8 * scale), y, scale, colour, "%s", text);
}
static void build(void)
{
    g_nitems = 0;
    restart_avail_update();   /* ideas_1129 RESTART NOW: offered while a next-start row differs (the menu open only) */
    float fps = 0, ms = 0;
    dpl_render_rate(&fps, &ms);
    item(X0, 22, 2, DPL_TXT_CYAN, "DRIVER PL VITA OPTIONS");
    item_right(22, 2, DPL_TXT_YELLOW, "RELEASE " DPL_RELEASE);   /* the second item: the title's size (MENU_PX) */
    int tgap = 32;                                /* port (12-24): between two tabs in the game's font: less when seven of them would not fit */
    if (g_menu_font) {
        int w = 0;
        for (int p = 0; p < g_npages; ++p) w += dpl_render_text_width(k_pages[p], 1, MENU_PX(2, 2) / 28.0f);
        if (g_npages > 1 && w + tgap * (g_npages - 1) > 930 - X0) tgap = (930 - X0 - w) / (g_npages - 1);
    }
    for (int p = 0, x = X0; p < g_npages; ++p) {
        const char *const name = g_menu_font ? k_pages[p] : k_pages8[p];
        item(x, 51, 2, p == g_page ? DPL_TXT_YELLOW : DPL_TXT_GREY, " %s ", name);   /* (the font has no brackets) */
        x += g_menu_font ? dpl_render_text_width(name, 1, MENU_PX(2, 2) / 28.0f) + tgap : ((int)strlen(name) + 2) * 16;
    }
    int y = ROWS_Y;
    const char *help = "";
    char hb[200];
    if (g_page != PG_DEV) {
        opt_t *list[NLIST];
        unsigned n = page_opts(g_page, list);
        if (g_cur[g_page] >= (int)n) g_cur[g_page] = n ? (int)n - 1 : 0;
        while (g_cur[g_page] + 1 < (int)n && list[g_cur[g_page]]->kind == K_HEAD) ++g_cur[g_page];   /* never on a header */
        /* a window of ROWS rows that follows the cursor (the PERFORMANCE page grew past the screen) */
        static int top[PG_N];
        int c = g_cur[g_page];
        {   const int up = c > 0 && list[c - 1]->kind == K_HEAD ? c - 1 : c;   /* a group's first row brings its header */
            if (up < top[g_page]) top[g_page] = up; }
        if (c >= top[g_page] + ROWS) top[g_page] = c - ROWS + 1;
        if (top[g_page] > (int)n - ROWS) top[g_page] = (int)n > ROWS ? (int)n - ROWS : 0;
        if (top[g_page] < 0) top[g_page] = 0;
        if (top[g_page] > 0) item(X0 + 46 * 16, ROWS_Y - 14, 1, DPL_TXT_GREY, "- MORE ABOVE -");
        if (top[g_page] + ROWS < (int)n) item(X0 + 46 * 16, ROWS_Y + ROWS * ROW - 2, 1, DPL_TXT_GREY, "- MORE BELOW -");
        for (unsigned i = (unsigned)top[g_page]; i < n && (int)i < top[g_page] + ROWS; ++i, y += ROW) {
            if (list[i]->kind == K_HEAD) { item(X0, y, 2, DPL_TXT_CYAN, "- %s -", list[i]->name); continue; }
            char v[32];
            value_text(list[i], v, sizeof v);
            int sel = (int)i == g_cur[g_page];
            const int grey = row_grey(list[i]);              /* R450: a row that can't be set now (as the DEV page's unused entries) */
            const int idle = !grey && row_idle(list[i]);     /* R457: set, but not active now (FAST SHADOWS without SHADOWS FULL) */
            if (sel) item(X0, y, 2, DPL_TXT_YELLOW, ">");
            item(X0 + 16, y, 2, sel ? DPL_TXT_YELLOW : grey || idle ? DPL_TXT_GREY : DPL_TXT_WHITE, "%s", list[i]->name);
            item(g_menu_font ? 600 : 672, y, 2, sel ? DPL_TXT_YELLOW : grey || idle ? DPL_TXT_GREY : list[i]->v == list[i]->dflt ? DPL_TXT_WHITE : DPL_TXT_ORANGE, "%s", v);
            if (sel) help = grey ? "HELD OFF NOW: NEEDS SEND CHANGED CONSTANTS ONLY ON (PORT PAGE) AND DRAW MERGE OFF (THIS PAGE)"
                                 : idle ? (list[i]->apply == ap_glowreal
                                           ? "NOT ACTIVE NOW: GLOW OR SPEED BLUR (SPECIAL PAGE) IS ON AND TAKES ITS PLACE"
                                           : list[i]->apply == ap_roadshine
                                           ? "NOT ACTIVE NOW: ROAD SHINE IS SET BY HAND ON THE DEV TABLE PAGE (MENU PAGES = FULL). PRESS CROSS THERE ON ITS RED, GREEN AND BLUE ROWS TO CLEAR IT"
                                           : list[i]->apply == ap_hdmodels
                                           ? "NOT ACTIVE NOW: UX0:DATA/DPLVITA/HD/HDMODELS.BIN IS MISSING OR DAMAGED. COPY IT THERE, THEN START THE GAME AGAIN"
                                           : list[i]->apply == ap_hdpaint
                                           ? "NOT ACTIVE NOW: HD CAR PAINTWORK NEEDS HD MODELS = TK + HIS CAR OR CAR ONLY (THIS PAGE), AND ITS FILE"
                                           : list[i]->apply == ap_roadstr
                                           ? "NOT ACTIVE NOW: ROAD REFLECTION STRENGTH NEEDS ROAD REFLECTIONS ON OR WEATHER = RAIN (THIS PAGE)"
                                           : list[i]->apply == ap_wheelfx
                                           ? "NOT ACTIVE NOW: WHEEL SPRAY + TRACKS NEEDS WEATHER = RAIN OR SNOW (THIS PAGE)"
                                           : list[i]->apply == ap_carmirror
                                           ? "NOT ACTIVE NOW: NEEDS WEATHER = RAIN (THIS PAGE)"
                                           : list[i]->apply == ap_snowlvl || list[i]->apply == ap_snowday
                                           ? "NOT ACTIVE NOW: NEEDS WEATHER = SNOW (THIS PAGE)"
                                           : list[i]->apply == ap_splashr
                                           ? "NOT ACTIVE NOW: NEEDS WEATHER = RAIN AND WHEEL SPRAY + TRACKS ON (THIS PAGE)"
                                           : list[i]->apply == ap_splashs
                                           ? "NOT ACTIVE NOW: NEEDS WEATHER = SNOW AND WHEEL SPRAY + TRACKS ON (THIS PAGE)"
                                           : list[i]->apply == ap_drdoor
                                           ? "NOT ACTIVE NOW: NEEDS SETUP FAST ON (NATIVE PAGE) AND DRAW SERIES ON (THIS PAGE), DRAW MERGE AND SETTER TIMERS OFF"
                                           : list[i]->apply == ap_drseries
                                           ? "NOT ACTIVE NOW: DRAW SERIES WAITS WHILE DRAW MERGE IS ON (DEBUG PAGE)"
                                           : list[i]->apply == ap_shadowdist
                                           ? "NOT ACTIVE NOW: SHADOW DISTANCE ACTS ONLY WITH SHADOWS FULL (THIS PAGE)"
                                           : list[i]->apply == ap_bldshadow
                                           ? "NOT ACTIVE NOW: BUILDING SHADOWS ACT ONLY WITH SHADOWS FULL (THIS PAGE)"
                                           : list[i]->apply == ap_carshadow
                                           ? "NOT ACTIVE NOW: CAR SHADOWS ACT ONLY WITH SHADOWS FULL (THIS PAGE)"
                                           : "NOT ACTIVE NOW: FAST SHADOWS ACTS ONLY WITH SHADOWS FULL (PERFORMANCE PAGE)")
                                 : help_live(list[i]->help, hb, sizeof hb);
        }
        if (!n) item(X0, y, 2, DPL_TXT_GREY, " (NOTHING IN THIS BUILD)");
    } else if (!g_tw_ok) {
        item(X0, y, 2, DPL_TXT_GREY, " THE GAME HASN'T BUILT ITS TABLE YET");
    } else {
        int c = g_cur[PG_DEV];
        if (c < g_top_dev) g_top_dev = c;
        if (c >= g_top_dev + ROWS) g_top_dev = c - ROWS + 1;
        for (int i = g_top_dev; i < TW_N && i < g_top_dev + ROWS; ++i, y += ROW) {
            char nm[40];
            tw_name((unsigned)i, nm, 31);
            int sel = i == c, live = k_tw_live[i];
            int col = sel ? DPL_TXT_YELLOW : !live ? DPL_TXT_GREY : g_tw_set[i] ? DPL_TXT_ORANGE : DPL_TXT_WHITE;
            item(X0, y, 2, col, "%s%2d %-30s", sel ? ">" : " ", i, nm);
            item(X0 + 36 * 16, y, 2, col, "%d", (int)g_tw_val[i]);
            item(X0 + 44 * 16, y + 4, 1, live ? DPL_TXT_GREEN : DPL_TXT_GREY, "%s", live ? "READ BY THE GAME" : "UNUSED IN RETAIL");
        }
        snprintf(hb, sizeof hb, "RANGE %d..%d, GAME VALUE %d%s", (int)tw_min((unsigned)c), (int)tw_max((unsigned)c), (int)g_tw_orig[c],
                 k_tw_live[c] ? "" : " - NO RETAIL CODE READS THIS ONE");
        help = hb;
    }
    g_help_at = (int)g_nitems;
    if (g_menu_font) help_wrap(help);
    item(X0, ROWS_Y + ROWS * ROW + 12, 1, DPL_TXT_CYAN, "%s", help);
    if (workers_off()) item(X0, 491, 1, DPL_TXT_RED, "WORKER THREADS ARE OFF: MUCH SLOWER. HOLD L + R AT START, SET THEM TO ON");
    else item(X0, 491, 1, DPL_TXT_GREY, g_page == PG_DEV ? "UP/DOWN CHOOSE  LEFT/RIGHT CHANGE (HOLD SQUARE: X10)  X: GAME VALUE  L/R: PAGE  O: CLOSE"
                                                   : "UP/DOWN CHOOSE  LEFT/RIGHT CHANGE  X: TOGGLE  L/R: PAGE  O: CLOSE (SAVED)");
    item(X0, 516, 1, DPL_TXT_WHITE, "PORT BY BADMANWAZZY37");
    char last[80];
    snprintf(last, sizeof last, "BUILD " DPL_BUILD_LABEL "   %.1f FPS  %.0f MS BEFORE PAUSE", (double)fps, (double)ms);
    item_right(516, 1, DPL_TXT_GREY, last);
}
static void change(int dir, unsigned held)
{
    if (g_page == PG_DEV) {
        if (!g_tw_ok) return;
        unsigned i = (unsigned)g_cur[PG_DEV];
        int32_t lo = tw_min(i), hi = tw_max(i), span = hi - lo, step = span > 300 ? span / 100 : 1;
        if (held & SCE_CTRL_SQUARE) step *= 10;
        int64_t v = (int32_t)g_tw_val[i] + (int64_t)dir * step;
        if (v < lo) v = lo;
        if (v > hi) v = hi;
        tw_set(i, (uint32_t)v);
        return;
    }
    opt_t *list[NLIST];
    unsigned n = page_opts(g_page, list);
    if (!n) return;
    opt_t *o = list[g_cur[g_page]];
    if (o->kind == K_INFO || o->kind == K_HEAD) return;
    int v = o->v + dir * o->step;
    if (o->kind == K_BOOL) v = dir ? !o->v : o->v;
    if (v < o->min) v = o->min;
    if (v > o->max) v = o->max;
    if (v && row_grey(o)) v = 0;                     /* R450: held off now (MATRICES ON RENDER THREAD: row_grey) */
    o->v = v;
}
static void menu_run(void)
{
    MLOG("opened\n");
    {   extern void dpl_pad_menu_opened(void) __attribute__((weak));   /* R443 (port, 11-15): PAD REPLAY / RECORD note the open (vita/xk_os_vita_dpl.c) */
        if (dpl_pad_menu_opened) dpl_pad_menu_opened(); }
    {   static int font_tried;   /* r392: on the first open: 512 KB of pages, kept */
        if (!font_tried) {
            font_tried = 1;
            g_menu_font = dpl_render_font_load("ux0:data/DPLVita/font") == 0;
            if (!g_menu_font) MLOG("[fail] the game's font not loaded: the menu stays in the port's font\n");
        }
    }
    switch_check("open");
    g_npages = dpl_menu_level ? PG_ESSENTIAL : PG_N;       /* port (12-24): MENU PAGES */
    if (g_page >= g_npages) g_page = PG_PERF;
    SceCtrlData c;
    sceCtrlPeekBufferPositive(0, &c, 1);
    unsigned prev = c.buttons, rep = 0;
    uint64_t rep_at = 0;
    for (;;) {
        sceCtrlPeekBufferPositive(0, &c, 1);
        uint64_t now = sceKernelGetProcessTimeWide();
        unsigned b = c.buttons, press = b & ~prev;
        const unsigned dirs = SCE_CTRL_UP | SCE_CTRL_DOWN | SCE_CTRL_LEFT | SCE_CTRL_RIGHT;
        if (press & dirs) { rep = press & dirs; rep_at = now + 350000; }
        else if ((b & rep) && now >= rep_at) { press |= b & rep; rep_at = now + 70000; }
        else if (!(b & rep)) rep = 0;
        prev = b;
        if (press & (SCE_CTRL_CIRCLE | SCE_CTRL_START)) break;
        if (press & (SCE_CTRL_RTRIGGER | SCE_CTRL_TRIANGLE)) g_page = (g_page + 1) % g_npages;
        if (press & SCE_CTRL_LTRIGGER) g_page = (g_page + g_npages - 1) % g_npages;
        {
            opt_t *list[NLIST];
            int n = g_page == PG_DEV ? TW_N : (int)page_opts(g_page, list);
            if (n) {
                if (press & SCE_CTRL_UP) do g_cur[g_page] = (g_cur[g_page] + n - 1) % n; while (g_page != PG_DEV && list[g_cur[g_page]]->kind == K_HEAD);
                if (press & SCE_CTRL_DOWN) do g_cur[g_page] = (g_cur[g_page] + 1) % n; while (g_page != PG_DEV && list[g_cur[g_page]]->kind == K_HEAD);
            }
        }
        if (press & SCE_CTRL_LEFT) change(-1, b);
        if (press & SCE_CTRL_RIGHT) change(1, b);
        if (press & SCE_CTRL_CROSS) {
            if (g_page == PG_DEV) { if (g_tw_ok) tw_set((unsigned)g_cur[PG_DEV], g_tw_orig[g_cur[PG_DEV]]); }
            else {
                opt_t *list[NLIST];
                unsigned n = page_opts(g_page, list);
                if (n) { opt_t *o = list[g_cur[g_page]]; if (o->kind == K_INFO || o->kind == K_HEAD) {} else if (o->kind == K_BOOL) o->v = !o->v && !row_grey(o); else o->v = o->dflt; }   /* R450: row_grey (change) */
            }
        }
        build();
        if (g_menu_font) { const unsigned un = menu_ui_build(); dpl_render_menu_show_ui(g_ui, un, g_items, g_nitems, 1); }
        else dpl_render_menu_show(g_items, g_nitems, 1);
    }
    MLOG("closed\n");
}

/* ideas_1129 RESTART NOW (Port, rev 2): a refusal - a [fail] line, and the reason on screen for 2 s (the game held, as in the
 * menu; HITCH LOG leaves that frame out); the game goes on (the coordinator's Q18: a visible menu line + a log line) */
static void restart_refused(const char *screen, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void restart_refused(const char *screen, const char *fmt, ...)
{
    extern void dpl_hitch_menu_ran(void) __attribute__((weak));
    char why[240];
    va_list ap; va_start(ap, fmt);
    vsnprintf(why, sizeof why, fmt, ap);
    va_end(ap);
    MLOG("[fail] RESTART NOW refused: %s: the game goes on (quit and start it by hand, or set RESTART NOW again)\n", why);
    g_nitems = 0;
    item(X0, 220, 2, DPL_TXT_ORANGE, "RESTART NOW REFUSED");
    item(X0, 260, 1, DPL_TXT_WHITE, "%s", screen);
    item(X0, 290, 1, DPL_TXT_GREY, "THE GAME GOES ON. QUIT AND START IT BY HAND, OR SET RESTART NOW AGAIN");
    dpl_render_menu_show(g_items, g_nitems, 1);
    sceKernelDelayThread(2000 * 1000);
    if (dpl_hitch_menu_ran) dpl_hitch_menu_ran();
}
static void restart_now(const char *names, int n, unsigned waited_ms)   /* restart_poll: everything idle (game thread) */
{
    if (!g_close_saved && !options_save()) {   /* rev 2 (F10): the close's save reused; a failed one is tried once more here */
        restart_refused("THE SETTINGS COULD NOT BE SAVED", "%s not saved (the [fail] line above says why): the next start would not see %s",
                        OPTIONS_FILE, names);
        return;
    }
    MLOG("RESTART NOW: restarting the game for %s (%d row%s); pad files idle, 0 game files open for writing (waited %u ms)\n",
         names, n, n == 1 ? "" : "s", waited_ms);
    g_nitems = 0;
    item(X0, 250, 2, DPL_TXT_YELLOW, "SAVED - RESTARTING THE GAME");
    dpl_render_menu_show(g_items, g_nitems, 1);
    dpl_log_sync();                                 /* LoadExec is no exit(): main's atexit dpl_log_sync would not run */
    sceKernelDelayThread(300 * 1000);              /* the line on screen, the card idle */
    const int r = sceAppMgrLoadExec("app0:eboot.bin", NULL, NULL);   /* rev 2 (F3): the crash handler stays registered */
    restart_refused("THE GAME COULD NOT BE STARTED AGAIN", "sceAppMgrLoadExec returned 0x%08X (the settings are saved)", (unsigned)r);
}
static void restart_poll(void) __attribute__((noinline, cold));   /* rev 2: out of dpl_menu_frame (C3-listed): one cold BL there */
static void restart_poll(void)   /* each frame boundary while a request waits, right after opts_apply (game thread) */
{
    extern int dpl_pad_io_idle(int *why) __attribute__((weak));                      /* vita/xk_os_vita_dpl.c (rev 2, F2) */
    extern int dpl_guest_writes_open(char *path, unsigned cap) __attribute__((weak));   /* vita/xk_os_vita_dpl.c (rev 2, Q18) */
    char names[96], gp[96];
    const int n = restart_rows(names, sizeof names);
    if (!n) { g_restart_req = 0; MLOG("RESTART NOW: not restarted: no next-start row differs from this boot's value now\n"); return; }
    if (!dpl_pad_io_idle || !dpl_guest_writes_open) {
        g_restart_req = 0;
        restart_refused("THIS BUILD CANNOT CHECK ITS OPEN FILES", "vita/xk_os_vita_dpl.c has no dpl_pad_io_idle / dpl_guest_writes_open in this build");
        return;
    }
    int why = 0;
    const int pad_idle = dpl_pad_io_idle(&why);
    if (!pad_idle && why == 1) { g_restart_req = 0; restart_refused("PAD RECORD IS ON: TURN IT OFF FIRST", "PAD RECORD is on (its file is open)"); return; }
    if (!pad_idle && why == 2) { g_restart_req = 0; restart_refused("PAD REPLAY IS RUNNING: TURN IT OFF OR LET IT END", "PAD REPLAY is running"); return; }
    const int gw = dpl_guest_writes_open(gp, sizeof gp);
    const unsigned waited_ms = (unsigned)(sceKernelGetProcessTimeWide() - g_restart_t0) / 1000u;   /* 32-bit: no 64-bit divide helper */
    if (pad_idle && !gw) { g_restart_req = 0; restart_now(names, n, waited_ms); return; }
    if (waited_ms < 2000u) return;   /* Q18: the bounded wait; the game goes on, so its own save and the pad helper can finish */
    g_restart_req = 0;
    if (!pad_idle) restart_refused("PAD RECORD IS STILL WRITING ITS FILE", "PAD RECORD's end still being written after %u ms (dpl_padio)", waited_ms);
    else restart_refused("THE GAME IS STILL WRITING A FILE (A SAVE?)", "the game still has %d file%s open for writing after %u ms (the last opened: %s)",
                         gw, gw == 1 ? "" : "s", waited_ms, gp);
}

void dpl_menu_frame(void)
{
    if (!g_loaded) {
        g_loaded = 1; options_load();
        for (unsigned i = 0; i < NOPTS; ++i) if (!strcmp(g_opts[i].key, "menuaccess")) dpl_menu_access = g_opts[i].v;   /* r329: before any open */
        {   /* R443 (port, 11-15): fix pass: PAD RECORD / PAD REPLAY started by the boot start (vita/dpl_main.c dpl_pad_boot): the rows show ON, nothing applied */
            extern int dpl_pad_rec __attribute__((weak)), dpl_pad_play __attribute__((weak));
            for (unsigned i = 0; i < NOPTS; ++i)
                if ((!strcmp(g_opts[i].key, "padrec") && &dpl_pad_rec && dpl_pad_rec) || (!strcmp(g_opts[i].key, "padplay") && &dpl_pad_play && dpl_pad_play))
                    g_opts[i].v = g_opts[i].was = 1;
        }
        if (xk_fixdt_on()) {   /* R443 (port, 11-15): FIXED DT's rate set at boot (the boot start, vita/dpl_main.c): staged_fixdt's
                                * row "fixdt" shows it (cosmetic: its apply writes the same rate). Found by key: builds without the row */
            static const int k_row_hz[] = { 0, 30, 60, 20 };   /* the row's choices (staged_fixdt's k_fixdt_hz) */
            const int hz = xk_fixdt_hz();
            int found = 0;
            for (unsigned i = 0; i < NOPTS; ++i) {
                if (strcmp(g_opts[i].key, "fixdt")) continue;
                found = 1;
                int c = -1;
                for (unsigned k = 1; k < sizeof k_row_hz / sizeof k_row_hz[0]; ++k) if (k_row_hz[k] == hz && (int)k <= g_opts[i].max) c = (int)k;
                if (c < 0) MLOG("[fail] FIXED DT: %d Hz from the boot is none of the FIXED DT row's choices: the row shows %d\n", hz, g_opts[i].v);
                else { g_opts[i].v = g_opts[i].was = c; MLOG("FIXED DT: %d Hz from the boot, shown on its row\n", hz); }
            }
            if (!found) MLOG("[fail] FIXED DT: %d Hz from the boot, no FIXED DT row in this menu to show it or turn it off\n", hz);
        }
        {   /* R446 (port, 11-16): DECOMP TIMERS started by the boot start (pad_boot.txt "timers", vita/xk_os_vita_dpl.c dpl_pad_boot, before the
             * guest's first instruction): the row shows ON for this boot (unsaved: the next boot is OFF again, pad_boot.txt is one-shot) */
            extern int dpl_boot_timers __attribute__((weak));
            if (&dpl_boot_timers && dpl_boot_timers)
                for (unsigned i = 0; i < NOPTS; ++i)
                    if (!strcmp(g_opts[i].key, "timers") && g_opts[i].avail()) { g_opts[i].v = g_opts[i].was = 1; xk_os_log("[options] timers ON from pad_boot.txt (this boot only)\n"); }
        }
        options_off_default_line(g_opts_got);    /* R446: after the boot starts' rows (PAD RECORD / REPLAY, FIXED DT, DECOMP TIMERS) */
        restart_capture();                       /* ideas_1129 RESTART NOW: this boot's values of the next-start rows */
    }
    tw_capture();
    if (g_open_req && dpl_menu_access >= 2) g_open_req = 0;   /* asked for before options.txt was read */
    int menu_ran = 0;
    if (g_open_req) {
        g_open_req = 0;
        menu_run();
        g_release_wait = 1;
        menu_ran = 1;
        {   extern void dpl_hitch_menu_ran(void) __attribute__((weak));   /* R443 (port, 11-15): HITCH LOG leaves this frame out (the menu held it) */
            if (dpl_hitch_menu_ran) dpl_hitch_menu_ran(); }
    }
    const opt_t *const ab_flip = ab_frame(menu_ran);   /* E2 (R428): A/B ROW, never with the menu open; before the save */
    if (menu_ran) g_close_saved = options_save();   /* ideas_1129 RESTART NOW (rev 2, F10): restart_now reuses this save */
    if (menu_ran || ab_flip)
        for (unsigned i = 0; i < NOPTS; ++i)   /* r413: with the old value, so a run's segments can be rebuilt from the log (E2: a flip's row alone) */
            if (g_opts[i].v != g_opts[i].was && (menu_ran || &g_opts[i] == ab_flip)) MLOG("%s = %d (was %d)\n", g_opts[i].key, g_opts[i].v, g_opts[i].was);
    opts_apply();
    if (g_restart_req) restart_poll();   /* ideas_1129 RESTART NOW (rev 2, F4): after every row's apply and tw_apply */
    if (dpl_asyncrd_frame) {   /* material (11-02): before any job forks; the first row on in the list below, or none */
        static const char *const k_async_block[] = { "tickmode", "entitypar", "vehpar", "vehparjobs", "agentspar", "m6ground",
            "m7lag", "groupg", "physlag", "par", "mmuwatch", "mmuimage", "arena1mb", "fixdt" };   /* fixdt (E5): reads land at a fixed frame */
        static short ix[sizeof k_async_block / sizeof k_async_block[0]];
        static int ixed;
        if (!ixed) {
            ixed = 1;
            for (unsigned b = 0; b < sizeof ix / sizeof ix[0]; ++b) {
                ix[b] = -1;
                for (unsigned i = 0; i < NOPTS; ++i) if (!strcmp(g_opts[i].key, k_async_block[b])) ix[b] = (short)i;
            }
        }
        const char *blocked = NULL;
        for (unsigned b = 0; b < sizeof ix / sizeof ix[0] && !blocked; ++b) if (ix[b] >= 0 && g_opts[ix[b]].v) blocked = k_async_block[b];
        if (!blocked && xk_fixdt_on()) blocked = "fixdt";   /* R443 (port, 11-15): FIXED DT: reads land at a fixed frame, whatever the row shows (a boot start sets the clock, not the row) */
        /* P2 (11-05): VEHICLE JOB LATE JOIN's switch, with the other tick jobs off: read at the fork. VEHICLES OWN CORE blocks ASYNC only
         * without it (the late join's guards and reasons: results/f1_latejoin_1105.txt) */
        {   extern int dpl_veh_job __attribute__((weak));
            int others = 0;                  /* (tickmode ... physlag, the list's first 9: the ticks elsewhere, or typed parts in a tick that would join the job there) */
            for (unsigned b = 0; b < 9u; ++b) others |= ix[b] >= 0 && g_opts[ix[b]].v;
            /* value 3, the first device A/B: job on and off in turn, flipped when the render report's table resets, so each "second tick (0x134E50)" table is one state and its neighbour is nearly the same street */
            extern uint32_t dpl_tick_frames __attribute__((weak));
            static uint32_t ab_last; static int ab_on = 1;
            if (g_vjlate_row == 3 && &dpl_tick_frames) {
                const uint32_t f = dpl_tick_frames;
                if (f < ab_last) { ab_on = !ab_on; xk_os_log("[veh job] A/B: the next [render] table has the job %s\n", ab_on ? "on" : "off"); }
                ab_last = f;
                if (!ab_on && &dpl_veh_job) dpl_veh_job = 0;   /* (the row's apply put it back this frame: it runs each frame while on) */
            }
            const int vl_on = g_vjlate_row && !others && !(g_vjlate_row == 3 && !ab_on);
            if (&dpl_vehjob_late) dpl_vehjob_late = vl_on;
            if (&dpl_vehjob_placeahead) dpl_vehjob_placeahead = g_vjpa_row || (vl_on && g_vjlate_row != 2);
            if (&dpl_vehjob_late_fs) dpl_vehjob_late_fs = g_vjfs_row && vl_on;   /* P2 (11-07): JOIN AT FRAME START, with the late mode only */
            if (!blocked && &dpl_veh_job && dpl_veh_job && !(&dpl_vehjob_late && dpl_vehjob_late)) blocked = "vehjob"; }
        dpl_asyncrd_frame(blocked);
    }
    {   extern void dpl_mmu_frame(void) __attribute__((weak));   /* material (10-30): K5a-c, off = three loads */
        if (dpl_mmu_frame) dpl_mmu_frame(); }
    if (&dpl_no_far_city_applies) {   /* material (11-03): a line when NO DISTANT CITY hid its tiles */
        static uint32_t seen;
        if (dpl_no_far_city_applies != seen) { seen = dpl_no_far_city_applies; MLOG("nofarcity: %u applies, %u tiles hidden\n", (unsigned)seen, (unsigned)dpl_no_far_city_hidden); }
    }
    if (&dpl_props0_react_made) {   /* material (11-04): a line when REACT, LIMIT made or removed a body */
        static uint32_t seen;
        const uint32_t now_ = dpl_props0_react_made + dpl_props0_react_capped + dpl_props0_react_timed + dpl_props0_react_exempt + dpl_props0_react_held + dpl_props0_react_par;
        if (now_ != seen) { seen = now_; MLOG("props0: react %u bodies, %u gone by the limit, %u by the timer, %u exempt, %u held to no body, %u on a part\n", (unsigned)dpl_props0_react_made, (unsigned)dpl_props0_react_capped, (unsigned)dpl_props0_react_timed, (unsigned)dpl_props0_react_exempt, (unsigned)dpl_props0_react_held, (unsigned)dpl_props0_react_par); }
    }
    if (&dpl_props0_vanished) {   /* material (11-03): a line when VANISH WHEN HIT took a hit */
        static uint32_t seen;
        if (dpl_props0_vanished != seen) { seen = dpl_props0_vanished; MLOG("props0: %u hits vanished, %u kept their body\n", (unsigned)seen, (unsigned)dpl_props0_kept); }
    }
    if (&dpl_props0_applies) {   /* material (11-03): a line when NO PROPS hid a sector's objects */
        static uint32_t seen;
        if (dpl_props0_applies != seen) { seen = dpl_props0_applies; MLOG("props0: %u sector applies, %u objects hidden\n", (unsigned)seen, (unsigned)dpl_props0_hidden); }
    }
    {   extern void dpl_pmu_frame(void) __attribute__((weak));   /* r379: PMU COUNTERS, off = two loads */
        if (dpl_pmu_frame) dpl_pmu_frame(); }
    if (g_osd) {
        float fps = 0, ms = 0;
        char t[128];
        dpl_render_rate(&fps, &ms);
        /* with the size each frame is drawn at, what the renderer takes it for (the render scale's choice) and the game's
         * state id (S93 racing; -- not readable) */
        int d = dpl_render_get(DPL_RS_DRAWN), fc = dpl_render_get(DPL_RS_FRAME), sid = dpl_render_get(DPL_RS_STATE);
        char ss[4] = "--";
        if (sid >= 0) snprintf(ss, sizeof ss, "%02X", (unsigned)sid & 0xFFu);
        int n = snprintf(t, sizeof t, "%.1f FPS  %.0f MS  %dX%d %s S%s%s", (double)fps, (double)ms, (d >> 16) & 0xFFFF, d & 0xFFFF,
                         fc == 2 ? "PAUSE" : fc == 1 ? "MENU" : "GAME", ss,
                         g_lvl_note ? "  RESUME TO SWITCH" : have_freecam() && dpl_freecam ? "  FREE CAM" : g_fc_want ? "  FREE CAM (WAITING)" : "");
        /* with the draw passes off core 0, a second row: their ms a frame and the game thread's waits (dpl_offload.c) */
        extern int dpl_offload_osd(char *out, unsigned cap) __attribute__((weak));
        char dp[80];
        if (dpl_offload_osd && n > 0 && (unsigned)n < sizeof t && dpl_offload_osd(dp, sizeof dp))
            snprintf(t + n, sizeof t - (unsigned)n, "\n%s", dp);
        dpl_render_osd(t);
    } else dpl_render_osd(g_lvl_note ? g_lvl_note : "");
}


extern int dpl_tick60_probe(char *out, unsigned cap, uint64_t now_us) __attribute__((weak));   /* recchain (11-05): 60 HZ GAME TICKS: read only, prints only with the row on */
extern int dpl_traffic_probe(char *out, unsigned cap, uint64_t now_us) __attribute__((weak));   /* P2 (11-09): tick60 rev d, the traffic sweep's rate; read only, in a level */
void dpl_menu_switch_check_5s(void)
{
    switch_check("5 s");
    if (dpl_tick60_probe) { char pb[384]; if (dpl_tick60_probe(pb, sizeof pb, sceKernelGetProcessTimeWide())) MLOG("%s\n", pb); }
    if (dpl_traffic_probe) { char pb[320]; if (dpl_traffic_probe(pb, sizeof pb, sceKernelGetProcessTimeWide())) MLOG("%s\n", pb); }
    if (&dpl_group_g)
        MLOG("light slots: dpl_group_g %d, worker %d; tick frames %u, skipped %u\n", dpl_group_g, &dpl_group_g_worker ? dpl_group_g_worker : -9,
             &dpl_tick_frames ? dpl_tick_frames : 0u, &dpl_tick_skipped ? dpl_tick_skipped : 0u);
}