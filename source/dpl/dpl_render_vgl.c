/* dpl_render_vgl.c - Driver: Parallel Lines' renderer on the PS Vita: Xita's D3D8 HLE state (xd3d.c,
 * xd3d_dpl.inc) drawn with vitaGL.
 *
 * Xita's model, kept: the game's D3D calls are answered at the API (no NV2A, no pushbuffer); the GPU reads
 * the game's own vertices, indices and texels where they are in guest RAM (g_xram is GXM-mapped), and the
 * shaders are Xita's offline translations of the game's vertex programs and register-combiner definitions
 * (dpl_shaders_gen.c), compiled on the console once and cached by vitaGL in ux0:data/shader_cache.
 * vitaGL does the GXM plumbing: display, render targets, the shader patcher, state, uniforms.
 *
 * This file implements the four hooks xd3d.c calls (xd3d_r_clear, xd3d_r_draw, xd3d_r_present,
 * xd3d_r_state). First stage: the back buffer only - draws to other render targets are skipped - drawn
 * straight to the 960x544 display, the game's 640x480 viewport scaled to it (DPL_ASPECT=43 keeps 4:3).
 *
 * Zero copy, how:
 *   vertices  a GL buffer per stream whose storage is set to the guest pointer (vglBufferData), so
 *             glVertexAttribPointer offsets index straight into guest RAM;
 *   indices   the same with GL_ELEMENT_ARRAY_BUFFER (quads are rewritten to triangles in a small buffer);
 *   textures  a GL texture name whose SceGxmTexture is initialised over the guest texels
 *             (vglGetGxmTexture); vitaGL never owns that storage, so it never frees it. DXT is the
 *             exception: the Xbox keeps blocks in rows, GXM wants them twiddled, so those get a copy.
 *
 *   DPL_RENDER=0       no rendering (the null hooks' behaviour, for comparisons)
 *   DPL_ASPECT=43      4:3 pillarbox instead of the full screen
 *   DPL_VPCLIP=0       draws not clipped to their viewport (the NV2A clips them; see sc_rect)
 *   DPL_FBO_FLIP=0     the game's frame shown without turning it over (see present_frame)
 *   DPL_VSFIX=0        draws run the vertex program latched at select time, not the resident one (g_vsfix)
 *   DPL_RLOG=n         log the first n draws in full
 *   DPL_PSDBG=m        what the fragment programs output (see ps_text): 0 the picture, 1 texture 0, 2 vertex
 *                      colour 0, 3 the combiners' r0 before fog, 4 the fog factor
 *
 * While the game runs, ux0:data/DPLVita/rtrig.txt ("rlog=400 psdbg=2", either part optional) is read again
 * whenever its size or time changes (checked every 2 s): rlog logs the next n draws with their state,
 * constants and first vertex; psdbg switches the debug output. */
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <malloc.h>                         /* gxm58 B2 REV 3: mallinfo (the map block's line) */
#include <string.h>
#include "gxm/xgl_gl.h"                 /* gxm33: the GL declarations in use (no vitaGL header; no vitaGL code since the GPU layer) */
#include <psp2/gxm.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/io/devctl.h>                  /* gxm36: ux0's free space before a snapshot */
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include "xk.h"
#include "xd3d.h"
/* gxm47: N14 MATRICES ON RENDER THREAD, the GPU half (research/n14_port_half_1117/fix/GPU_HALF_SPEC.txt). Compiled in only
 * with an xd3d.h that has N14 (XD3D_N14, the Port half): then the records carry the token entries and exec_draw evaluates
 * them (xd3d_n14_apply), and dpl_render_n14 = 1 tells the Port so (its weak reference; without it the Port never defers and
 * hides the menu row). With an older xd3d.h none of it is compiled and the capability is absent: the same render as gxm46. */
#if defined(XD3D_N14) && XD3D_N14
#define DPL_N14 1
int dpl_render_n14 = 1;   /* N14 GPU half: records carry token entries, exec_draw evaluates them (GPU_HALF_SPEC 0a) */
#else
#define DPL_N14 0
#endif
#include "dpl_shaders.h"
#include "dpl_render.h"
#include "dpl_menu.h"                    /* the port's options menu (dpl_menu.c): its text is drawn here */
#include "xv_bc_layout.h"                /* Xita's Xbox -> GXM block order for DXT */

/* GPU-side buffers the CPU writes (texture copies, converted vertex streams, rings): uncached memory, since
 * the GPU does not see what sits in the CPU's caches - guest RAM is cached, so only data written long ago is
 * safe to read in place there. vgl_memalign is vitaGL's own (not in vitaGL.h). */
void *vgl_memalign(size_t alignment, size_t size, vglMemType type);
static void vgl_lock(void), vgl_unlock(void);   /* the render thread (below) */
static void *vgl_alloc_locked(uint32_t bytes, vglMemType type) { vgl_lock(); void *p = vgl_memalign(128, bytes, type); vgl_unlock(); return p; }
static void *gpu_alloc(uint32_t bytes) { return vgl_alloc_locked(bytes, VGL_MEM_RAM); }
/* Texture copies: CDRAM first, as vitaGL's own texture allocator does (and so the prototype's glTexImage2D
 * textures), then RAM. The CPU only writes them (write-combined), never reads them back. Measured in the
 * pause menu: no difference against RAM, so only textures go there (about 8 MB of the ~15 MB vitaGL leaves
 * free in CDRAM after its rings), the converted vertex streams (~30 MB) stay in RAM.
 * DPL_GPU_VRAM=0 / rtrig.txt vram=0: textures in RAM too. */
static int g_vram = -1;
static void *gpu_alloc_tex(uint32_t bytes)
{
    if (g_vram < 0) { const char *e = getenv("DPL_GPU_VRAM"); g_vram = !(e && !atoi(e)); }
    void *p = g_vram ? vgl_alloc_locked(bytes, VGL_MEM_VRAM) : NULL;
    return p ? p : gpu_alloc(bytes);
}

extern int xd3d_offscreen_rt;            /* xd3d.c: the current colour target is not the back buffer */
uint32_t xd3d_alpha_test(void);          /* xd3d.c: ref | func << 8 | enable << 16 */
uint32_t xd3d_render_state(unsigned st); /* xd3d.c: D3D__RenderState[st] (the deferred states live only there) */
void xv_fail_report(void);               /* xk_failwatch.c */
static void dpl_render_thread_init(void);
static void exec_draw(uint8_t *pl);

#define RLOG(...) xk_os_log("[render] " __VA_ARGS__)
#define RONCE(...) do { static int once_; if (!once_) { once_ = 1; RLOG(__VA_ARGS__); } } while (0)

#define DISP_W 960
#define DISP_H 544

/* X_D3DPixelContainer.Format, D3DDevice_Clear flags (as Xita's runtime/xv_d3d.h has them) */
#define X_FMT_FORMAT(f)   (((f) >> 8)  & 0xFF)
#define X_FMT_MIPS(f)     (((f) >> 16) & 0x0F)
#define X_FMT_USIZE(f)    (((f) >> 20) & 0x0F)
#define X_FMT_VSIZE(f)    (((f) >> 24) & 0x0F)
#define X_FMT_CUBEMAP     0x00000004u
#define X_D3DCLEAR_ZBUFFER   0x00000001u
#define X_D3DCLEAR_STENCIL   0x00000002u
#define X_D3DCLEAR_TARGET    0x000000F0u

static int g_on;                        /* dpl_render_init succeeded and DPL_RENDER != 0 */
static int g_float4_all;                /* defined with the vertex repack (below) */
/* P8 palettes are D3DCOLORs (A R G B in a word, as Xita's decoder reads them), but with GXM's P8_ARGB the
 * taxis and police cars came out light blue - red and blue swapped, the white and black cars unchanged:
 * GXM reads the palette words the other way round. rtrig.txt palswap=0 goes back to P8_ARGB. */
static int g_pal_abgr = 0;
static int g_rlog;                      /* draws still to log in full */
static uint32_t g_psdbg;                /* DPL_PSDBG / rtrig.txt psdbg */
static uint32_t g_vsdbg;                /* rtrig.txt vsdbg (vs_debug) */
static int g_skip_alpha_only;           /* rtrig.txt skipa=1: drop draws whose colour mask leaves only alpha (diagnosis) */
static int g_noz;                       /* rtrig.txt noz=1: no depth test at all (diagnosis) */
int dpl_lamp_glows = 1;                 /* the menu's LAMP GLOWS: 0 = the lamps' halos (0x314FE0's additive quads) are not drawn */
int dpl_car_glows = 1;                  /* the menu's CAR LIGHT GLOWS: 0 = the cars' light glows (vertex program 0x318440) are not drawn */
/* vs_colour_clamp (r213, the menu's LIGHTING: XBOX CLAMP): the NV2A clamps a vertex program's colour outputs oD0 / oD1 to
 * [0, 1] (D3D8 vs.1.1); the translated programs passed them on unclamped. DPL's world programs sum the sun, the ambient
 * and the baked vertex light (0x316B88: oD0 = light * c85.x) to above 1 near lamps and lit signs at night, and the pixel
 * shaders double it (t0 * v0 * 2): bricks above a shop sign and the street round a lamp came out up to 3x the texture,
 * not 2x (census light_psdbg2 / light_psdbg6, 2026-10-20: v0.r between 1 and 2 there). 1 = clamped as the NV2A; 0 =
 * the old unclamped colours. In the programs' key, so switching rebuilds them. */
int dpl_vcolor_clamp = 1;
/* gxm18 PROJECTIVE TEXTURES ONLY WHERE WRITTEN (the pause menu at 20 fps, 10-30): r336 reads every PROJECT2D stage at
 * xv_p2(c) = c.w != 0 ? c.xy / c.w : c.xy (the player's headlight). PROJECT2D is the NV2A's ordinary 2D mode - every
 * generated pixel shader has it on t0 - so every texture fetch of every draw became a dependent read (a divide and a
 * select before the fetch), which costs the SGX its texture prefetch: the pause view went from 30 fps (10-27) to 20.
 * A stage's w is only ever 0 or 1 unless the vertex program writes it: the translator starts each written output at
 * float4(0) (w = 0) and gives the ones it never writes float4(0, 0, 0, 1) (w = 1); xv_p2 returns c.xy for both
 * (xy / 1 = xy exactly). So a stage is read projective only when the draw's vertex program writes that oTn's w
 * (vs_wmask: a whole-register write, or a mask with w / a); the others go back to the plain tex2D(texN, coord.xy)
 * of r331 - the same pixels. 1 = only where written; 0 = every PROJECT2D stage projective (r336). In the programs'
 * key (bit 28), so switching rebuilds them. Menu row "PROJECTIVE TEXTURES ONLY WHERE WRITTEN", rtrig projw=. */
int dpl_proj_written = 1;
/* gxm58 B2 VERTEX CONSTANTS PACKED (research/gpu_b2_1127): a vertex program reads 7-24 % of the constant window vs_trim keeps
 * (R458 EV1 L1: 93 of 536 rows), and every draw uploaded the whole window into GXM's default uniform buffer (core 1). 1 = a
 * qualifying program's text reads dense slots c[0..M) (vs_remap) and both upload sites send only those M rows (vc_upload),
 * by the PROGRAM's own map, never this switch; 0 = the window, as before. In the programs' key (dbg bit 29), so a toggle
 * builds the other set and never mixes them. EXACT EXPECTED (the same values into the same operations), not yet proven on
 * the device (the replay census, D1): default 0. Menu row "VERTEX CONSTANTS PACKED" (the Port's: PORT page, next to DRAW PATH). */
int dpl_vs_remap = 0;
/* gxm92 PIXEL SHADERS FAST (R474; GPU backend 12-21, research/gpu_psfast_1221; NOTES_R474 4 A, ADD96 BA328 / BA333; the NFSC Vita
 * port's change, GPU 24.1 -> 20.1 ms on their game): 1 = the game's pixel programs compiled with vitaShaRK's fastprecision
 * (half precision where the compiler may), vertex programs as before. Key dbg bit 30 (program_for), so a toggle builds or
 * finds the other set and never mixes them; prog_texts starts such a fragment text with k_ps_fast_tag, which gives it its own
 * hash (cache file) and tells xgl_prog.c to compile it fast. Programs with a linear stage (swap bits 4..7: texel coordinates,
 * the movie quad) stay full precision. NOT EXACT (the picture may change; the user judges it): initializer 0 = the menu row's
 * default. Menu row "PIXEL SHADERS FAST" (PORT page, after VERTEX CONSTANTS PACKED). */
int dpl_ps_fastprec = 0;
/* gxm96 FOG KEYED (GPU backend 12-23, research/gpu_fogkey_1223, ADD96 BA379): the D3D fog mode is part of a program's key, as the alpha test is, instead of being worked out
 * by every pixel (xv_fogf's five modes: 19 of the 33 slots of the plain texture x light program, by fxc). Key bits 16-17 of `at`: FOG_NONE the vertex program's own factor
 * (FOGENABLE on, table mode NONE or not a mode), FOG_OFF no fog; neither: modes 1..3, or the row OFF: today's text. EXACT: the text is what xv_fogf returns for that mode.
 * While a keyed program compiles its draws go on with today's program, when that one is in the shader pack or cache (program_stand). Initializer 1 = the menu row's default */
int dpl_fog_key = 1;
#define FOG_NONE 0x10000u
#define FOG_OFF  0x20000u
#define FOG_KEYS (FOG_NONE | FOG_OFF)
static unsigned g_fk_n[3], g_fk_stand;   /* for the 5 s line: draws recorded with modes 1..3 / NONE / off; keyed programs drawn with today's for now */
/* gxm93 ROAD REFLECTIONS, WET ROAD (GPU backend 12-22, research/gpu_wetroad_1222; the user's ask, ADD96 BA351 / BA354): at night the road shows the picture
 * above it, mirrored. 0 off, 1 WET ROAD, 2 the pavements and lots too (gxm97, gxm/rain.inc: RAIN and the cheap program too). NOT EXACT: initializer 0 = the menu row's default.
 * Which draws: night draws the whole city with one program (vs 0x316B88, ps 0x3130B0), but the material stays its own: (mat[0] & 7Fh) == 2 and mat[1] == 1 = a
 * surface with a gloss mask in texture 0's alpha, mat[4] == 12h = road (02h water, 0Ah buildings). dpl_draw_mat is DrawRun's (src/dpl_drawrun_hle.c).
 * How: key bit 11 of `at` (wet_key, in xd3d_r_draw's zbit, so DRAW SERIES / DRAW MERGE compare it): its own program, never mixed with the plain one. The vertex
 * program mirrors the eye -> vertex direction about the world's up axis and projects it; the pixel program reads the last frame's small copy there (unit 1),
 * times the gloss, more at a grazing view. The copy: 256x128, a 4x8 box filter of the shown picture, made at the present only after a frame with such draws. */
int dpl_road_refl = 0;
/* gxm94 ROAD REFLECTION STRENGTH (12-22, the user's ask, ADD96 BA368): 0 LIGHT = 0.5 of the mirrored light, 1 STRONG = 1.0; FULL will use it too. Initializer 0 = the
 * row's default. A value, not a program: a wet record carries it in fog[3] (xv_fogcolor.w: 1.0 on every other record, read by no other program) */
int dpl_road_str = 0;
/* gxm97 WET GROUND + RAIN (12-23, the user's ask, research/gpu_wetrain_1223r2; gxm/rain.inc) */
int dpl_rain = 0;          /* menu row WEATHER (RAIN until gxm100): 0 off, 1 rain, 2 snow. NOT EXACT; initializer = the row's default */
int dpl_wheel_fx = 1;      /* gxm100: menu row WHEEL SPRAY + TRACKS (gxm/wheel.inc): acts only while dpl_rain_live; initializer = the row's default ON */
int dpl_car_mirror = 0;    /* gxm102: menu row CARS IN THE WET ROAD (gxm/wheel.inc, car_mirror): acts only while it rains. NOT EXACT; initializer = the row's default OFF */
int dpl_snow_lvl = 0;      /* gxm100: menu row SNOW ON THE GROUND, 0..3 = 1 LIGHT .. 4 DEEP; gxm101: 0 has its own program, 1..3 share one that reads the level; initializer = the row's default 1 LIGHT */
int dpl_splash_rain = 0, dpl_splash_snow = 1;   /* gxm100: menu rows WATER / SNOW FROM THE WHEELS, 0..2 = A FEW, B MANY, C BIG SPLASH, live; initializers = the rows' defaults (gxm101): water A, snow B */
int dpl_wet_old = 0;       /* test row WET ROAD SHADER: 1 = R479's program for ROAD REFLECTIONS = WET ROAD without rain; 2 (gxm99) = the new one with tex2Dproj (WET_PRJ). Initializer = the row's default */
int dpl_rain_live = 0;     /* 1 this frame rains, 2 it snows (the row, and only in the race state): set at each present; the menu file follows it (light, fog, shadows, sun, clouds) */
extern uint32_t dpl_draw_mat; extern int dpl_draw_mat_on;   /* decomp/dpl_drawrun_hle.c */
/* port (12-26, research/port_movielight_1226, the user's ask): MOVIE LIGHT, a row of its own since R495 (it was WEATHER's value 3). dpl_movie_live 1 = this frame has the light of the
 * mission movies: a blue sky with white clouds on the dome (rain.inc), a picture curve in the frame's last copy (ownfx.inc), light and fog values (the menu file, movie_env).
 * With RAIN or SNOW (dpl_rain_live): their sky, ground and shadows, a light between the two (the menu file's rain set), the curve.
 * dpl_movie_k = how much of it: 1 by day, down to 0 at night (the menu file, by the game's own night factor) */
int dpl_movie_light = 0;   /* menu row MOVIE LIGHT; initializer = the row's default OFF */
int dpl_movie_live = 0;
float dpl_movie_k = 1.0f;
/* port (12-26, research/port_look_1226, the user's ask): SATURATION 0..4 and NIGHT LIGHT 0..4, 2 = the game's own for both (initializers = the rows' defaults). The first is a value of the frame's last copy
 * (ownfx.inc), the second scales the environment's ambient and sun by the game's night factor (the menu file) and lifts or lowers the picture's middle in that copy (dpl_night_mid, 0 by day).
 * dpl_pic_live: this frame's picture is changed after it is drawn: 1 MOVIE LIGHT, 2 SATURATION, 4 NIGHT LIGHT; in the race state and its pause menu only, set at each present */
int dpl_saturation = 2, dpl_night_light = 2, dpl_pic_live = 0;
float dpl_night_mid = 0.0f;
/* port (12-26, research/port_hdswap_1226, the user's ask): menu row CAR REFLECTIONS: 0 the game's own, 1 the cars mirror a small copy of the last frame, 2 stronger (gxm/carenv.inc) */
int dpl_car_env = 0;
#define WET_BIT 0x800u
#define WET_W 256
#define WET_H 128
static GLuint g_wet_tex, g_wet_fbo;      /* the render thread's */
static GLuint g_env_tex, g_env_fbo; static int g_env_bad;   /* port (12-26) CAR REFLECTIONS: the frame's small copy (gxm/carenv.inc) */
static int g_wet_now, g_wet_bad;         /* 3 (port 12-26) a car with CAR REFLECTIONS; the draw being executed: 1 wet ground, 2 the overcast sky (gxm97); the copy could not be made */
static unsigned g_wet_olds;              /* gxm97: records of R479's program this frame: the copy they read is the plain one */
static int g_wet_has;                    /* port (12-26): the road's copy was made at least once (before, it is black: the cars' mirror waits for it) */
static unsigned g_wet_drawn, g_wet_n, g_wet_copies;   /* wet records this frame; for the 5 s line: wet records, copies */
static unsigned g_wet_k[5], g_wet_odd;   /* the recording thread: gloss-mask draws at night - road, water, buildings, another mat[4] (the last one), road blended (left dry) */
static const char k_ps_fast_tag[] = "// xv_fastprecision\n";   /* = xgl_prog.c's XGL_PS_FAST_TAG: change both together */
static unsigned g_psf_look[2], g_psf_lin;   /* gxm92: program lookups by set (bit 30 clear / set); with ON, those kept full (linear) */
static unsigned g_vr_progs, g_vr_kept, g_vr_rows_in, g_vr_rows_out;   /* gxm58: programs packed / kept whole; their window / packed rows */
static unsigned g_pw_proj[4], g_pw_plain, g_pw_progs;   /* programs built with stage t projective / a PROJECT2D stage read plain */
int dpl_wall_lights = 1;                /* the menu's LAMP LIGHT ON WALLS: 0 = the world programs' baked lamp light off (exec_draw) */
int dpl_floor_lights = 1;               /* the menu's LAMP LIGHT ON FLOORS: 0 = the ground's prelit blend off (exec_draw) */
static uint32_t g_skipvs[8];            /* rtrig.txt skipvs=<hex VA>[,<hex VA>...]: drop those vertex programs' draws (diagnosis) */
static unsigned g_nskipvs;
/* rtrig.txt census=1: every draw of the next frame, one line each (skipped ones with the reason) into
 * ux0:data/DPLVita/census.txt - a file of its own, so the log ring drops nothing; with shot=1 that frame
 * at full size in census.bmp too. Each new rtrig.txt with census=1 takes another (A/B with skipvs=). */
static int g_census_req, g_census_on, g_shot_req;   /* g_census_req: 1 rtrig.txt, 2 SELECT + TRIANGLE (gxm38); 3 census_k (gxm58) */
/* gxm58 (B2's D1, research/gpu_b2_1127): rtrig.txt census_k=K1,K2,.. (up to 8): with FIXED DT on, a census + .bmp of the frame
 * after the one the game built at main-loop advance K (decomp dpl_fixeddt_hle.c's dpl_fixdt_frames). The advance is the
 * GAME's: present_game_head (the game thread, once a frame, also inside the hand-off) pushes it; xd3d_r_present (whichever
 * thread presents, up to the overlap window behind) pops the same frame's - so a run whose present lags by one or two frames
 * fires on the same frame as one that doesn't. */
extern uint32_t dpl_fixdt_frames;            /* decomp dpl_fixeddt_hle.c (always linked: vita/CMakeLists.txt) */
extern int dpl_fixdt_hz;
static uint32_t g_ck[8];                     /* the advances asked for, ascending */
static unsigned g_ck_n, g_ck_i;              /* how many, the next one */
#define CK_RING 32u
static uint32_t g_ck_adv[CK_RING];           /* the game side's advance by closed frame */
static unsigned g_ck_push, g_ck_pop, g_ck_bad;
/* gxm58: the draws the render thread skipped since the last present (exec_present logs them for a census frame, then
 * zeroes them): 0 program not ready (setup_on_rt), 1 inputs not made (resolve_inputs: ring refusals), 2 BOUNDS DROP,
 * 3 a draw whose program index is not in the table (B2's guard) */
static unsigned g_fs[4];
/* gxm38: the census's file names without the extension: "census" (rtrig.txt, replaced each time: tools/census.py),
 * "census_<k>" for a requested one (dpl_render_census_request: k = 1, 2, ..., never over an older one, so several
 * captures can wait on the card for the next pull). Set at the census frame's start; census_finish and shot_full read it. */
static char g_census_name[24] = "census";
/* gxm38: SELECT + TRIANGLE (dpl_menu.c): a census of the next frame to census_<k>.txt, with shot != 0 that frame
 * as census_<k>.bmp too (rtrig.txt census=1 shot=1, from the pad). Any thread: xd3d_r_present takes it. */
void dpl_render_census_request(int shot)
{
    __atomic_store_n(&g_shot_req, shot != 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_census_req, 2, __ATOMIC_RELEASE);
}
/* rtrig.txt spool=1: the city spool manager ([0x339A38], its tick 0x1B4CF0) plans its region loads
 * (0x1BAB40) on one frame in 8 only - a counter at +0x176DC that cycles 0..7 - so at 4 fps it plans every
 * 2 s, against the Xbox's ~4 times a second, while the car keeps real-time speed. spool=1 zeroes the
 * counter every frame: a plan each frame (diagnosis; see tools/match for the names). */
static int g_spool_every;
/* rtrig.txt occl=0 / occl=1: the city's room/occluder culling switch, the byte 0x312938 (default 1; its
 * setter 0x2488D0). The batch draw loops 0x250F80 / 0x251130 and the single-instance cull 0x251760 test
 * each instance's box against the frustum (0x1E0F20) and, while it is set, the rooms (0x1E0B20, mask at
 * instance +0x58) and the occluders (0x1E0CC0); an instance found hidden is skipped, or with flag 0x20
 * has its detail bits cleared. Held at the given value every frame; absent = left alone. */
static int g_occl = -1;
/* rtrig.txt lodbudget=N: the city's full-detail budget. 0x231E00 picks each object's LOD; a full-detail pick
 * (flag 2) is kept only while 0x2279E0's counter [[[0x339C10]+8]+0x7BC] (incremented per pick) stays at or under
 * [0x310F84] = 30, else the object gets flag 4 (the low-detail meshes). The counter is reset only in the game's
 * update tick (0x22AB50 from 0x13502F) - so a paused game, or a frame whose picks outrun the resets, draws the
 * low layer (decomp session's static analysis). Held every frame; absent = left alone (30). */
static int g_lodbudget = -1;
/* The viewport as the clip (sc_rect): DPL_VPCLIP=0 at launch, or rtrig.txt vpclip=0 / vpclip=1 live (absent =
 * the launch setting), turns it off - the city then draws into the letterbox bars again (diagnosis). */
static int g_vpclip = 1, g_vpclip_env = 1;
static void mem_dump(const char *spec);  /* rtrig.txt dump= (below) */
static void mem_snapshot(void);           /* rtrig.txt snapshot=1 (below) */
static int g_snapshot_req;                /* set by poll_trigger (render thread), served by xd3d_r_present */
void dpl_render_snapshot_request(void) { __atomic_store_n(&g_snapshot_req, 1, __ATOMIC_RELEASE); }   /* r357: SELECT + SQUARE (dpl_menu.c) */
static int g_defer_inputs = 1, g_defer_env = 1;   /* vertex inputs made on the render thread (resolve_inputs) */
/* rtrig.txt wclip=0/1/2 (DPL_WCLIP=1: 2): which vertices count as hidden by DPL's w = 0 (vs_text); in the programs' key */
static int g_wclip = 0, g_wclip_env = 0, g_wclip_build;
/* rtrig.txt zclip=0: the game's depth clip planes ignored, as before r164 (zclip_window) */
static int g_zclip = 1;
static int g_gxd;                       /* the direct GXM draw path (defined in dpl_gxd.inc) */
static unsigned g_zclip_draws, g_zclip_empty;   /* this stats period: draws clipped, draws with nothing left */
static float g_zclip_last[2];                   /* the last window, in z/w */
/* gxm23: the NV2A's polygon offset (DPL: D3DRS_SOLIDOFFSETENABLE / 0x4D / 0x4E per draw - the decals on walls, windows
 * and graffiti; D3DRS_ZBIAS is routed the same way but unused), from xd3d_state.po_* onto
 * GXM's depth bias for filled triangles. gxm24, after R425 (the sign is right - NEGATED flickered constantly - and more
 * units flicker less, X16 best, none steady): the menu's DECAL DEPTH BIAS 0 off, 1 GXM (factor and units through
 * sceGxmSetFront/BackDepthBias, scaled by the two rows below), 2 VIEWPORT (the units as an exact D24 depth offset,
 * units / 0xFFFFFF, through the viewport's z offset - GXM's unit is not needed; the slope still through GXM),
 * 3 TEST: DECALS ON TOP (the decal draws, units < 0, pass the depth test always and write no depth: steady then = the
 * flicker is depth; still flickering = something else - order, visibility, alpha).
 * DECAL BIAS UNITS (dpl_zbias_u) x1 x4 x16 x64 x256 x1024, DECAL BIAS SLOPE (dpl_zbias_f)
 * x0 x1 x4 x16 x64 x256: GXM takes whole numbers for both, so its scale is likely fixed point, not GL's */
/* gxm25 defaults: VIEWPORT, units x1, slope x1 - R426 on the device: "the flickering stoped with viewport bias units x1 and
 * bias slope x1" (the Xbox's exact D24 step; GXM's own unit is finer than a D24 step, or clamped) */
int dpl_zbias = 2;
int dpl_zbias_u = 0;
int dpl_zbias_f = 1;
/* gxm79 SHADOW VOLUME BIAS (GPU backend, 12-15, GPU-27; the Port's row "volbias"): the shadow volumes - the draws state_capture
 * finds stencil-only (depth test on, no depth write, no colour, a stencil op INCR / DECR, wrap or not; DPL's 3191B0 pair, depth
 * GREATER: a volume face counts where it lies BEHIND the scene) - moved in the depth range by k_vb[dpl_vol_bias] Z24 steps, as DECAL
 * DEPTH BIAS's VIEWPORT mode moves the decals. NEAR (negative): toward the eye, so a volume face that touches a surface is not
 * counted behind it and that surface stays lit; FAR (positive, a test): the other way. Read on the recording thread once a draw (the
 * menu writes it: the user's switch). NOT EXACT: default 0 OFF. g_vb_draws: a count for the 5 s line only, never a signal. */
int dpl_vol_bias = 0;
static unsigned g_vb_draws;
/* gxm105 SHADOW SHAPES IN ONE PASS (GPU backend, 12-24, ADD96 BA433; the game's half: dpl/decomp/dpl_vol2s_hle.c, row "vol2s"). The game walks the list of shadow volumes twice, cull 0x900 with one
 * wrapping stencil op and cull 0x901 with the other. Between xd3d_r_vol2s(1) and (0) (below series.inc; the recording thread) a volume draw is recorded without culling and rstate_t.two says which
 * faces take its own ops; the others take them with INCR_WRAP and DECR_WRAP exchanged, and the second walk is left out. Stencil ALWAYS, no depth write, no colour, wrapping ops: the count does not
 * depend on the order, so the picture is the same. Any other draw in the walk is recorded as today, but its copy in the second walk is lost: a [fail] line, and no frame after it is taken. */
static int g_v2_on, g_v2_bad;                   /* the recording thread's */
static unsigned g_v2_n, g_v2_at;                /* volume draws taken (members of a series with them), for the 5 s line; g_draw_index at the walk's start */
static const float k_vb[7] = { 0.0f, -16.0f, -64.0f, -256.0f, -1024.0f, -4096.0f, 64.0f };
static unsigned g_zbias_draws;                  /* this stats period: draws with a bias */
static unsigned g_zbias_dec, g_zbias_tile;      /* of them: units < 0 (the decal clones), units > 0 (the sector tiles) */
static float g_zbias_last[2];                   /* the last one, as the Xbox wrote it (factor, units) */
static struct { int applied; GLenum dfunc; int dmask; float dr[2]; } g_zb_pre;   /* state_capture -> xd3d_r_draw (game thread) */
static int g_vstrim_off;   /* rtrig.txt vstrim=0: every program keeps all 192 constants (vs_trim); in the programs' key */
/* rtrig.txt garbcheck=1: the render thread looks at each draw's vertex constants and converted positions (v0) for
 * NaN, infinity or |value| > 1e7 and logs the draw - the giant flat triangles near traffic: bad constants or bad
 * vertices, and whose (diagnosis; ~1 ms a frame) */
static int g_garbcheck;
static unsigned g_garb_logged;
static int g_defer_tex = 1, g_defer_tex_env = 1; /* textures made on the render thread (tex_request / bind_texture) */
static int g_setup_rt = 1, g_setup_rt_env = 1;     /* programs chosen on the render thread (setup_on_rt; below) */
/* rtrig.txt vscdelta=0/1 (DPL_VSC_DELTA=0 at launch, the options menu): a draw's record carries only the vertex
 * constants changed since the last recorded draw (xd3d's dirty rows [vsc_dirty_lo, vsc_dirty_hi), kept by both
 * constant setters, xd3d.c and xd3d_dpl.inc), and the render thread keeps all 192 (g_vsc_rt), updated by every
 * record in order - instead of every draw copying the program's whole window. vsccheck=1: the records carry the
 * whole window too and the render thread compares (mismatches counted in the 5 s line). */
static int g_vsc_delta = 1, g_vsc_delta_env = 1, g_vsc_full = 1, g_vsc_check;
static float g_vsc_rt[192][4];
static unsigned g_vsc_bad, g_vsc_rows, g_vsc_recs;
/* gxm50 VERTEX UNIFORM CENSUS (step 0 of "vertex uniform bytes"; counting only, and only with the RENDER THREAD PROFILER
 * on - dpl_gxm_prof, rtrig.txt gxmprof=1 or its menu row; off, a draw passes two tests of it): 2a = the window uploaded vs the rows the
 * program reads (g_vu_rd by GL program, set in program_finish); 2b = per record, its changed span (vscdelta) counted per
 * row; the rows in >= 10 % of the last 5 s block's records are "hot"; a record whose span lies inside them would leave a
 * uniform buffer of the other rows as it was. Render thread writes, the 5 s line reads (counts, like the others). */
#define VU_PROGS 1024u
static uint8_t g_vu_rd[VU_PROGS];             /* rows read + 1 (0: not known) */
static uint32_t g_vu_row[192], g_vu_hot[6];
static unsigned g_vu_recs, g_vu_inhot, g_vu_hotn, g_vu_draws, g_vu_known;
static uint64_t g_vu_win, g_vu_read, g_vu_span;
static inline void vu_span(unsigned lo, unsigned n)
{
    if (lo >= 192u) { g_vu_recs++; return; }
    if (n > 192u - lo) n = 192u - lo;
    g_vu_span += n;
    unsigned in = 1;
    for (unsigned r = lo; r < lo + n; ++r) { g_vu_row[r]++; in &= g_vu_hot[r >> 5] >> (r & 31u); }
    g_vu_recs++; g_vu_inhot += in & 1u;
}
static inline void vu_draw(GLuint prog, int c_n)
{
    g_vu_draws++; g_vu_win += (unsigned)c_n;
    const unsigned rd = prog < VU_PROGS ? g_vu_rd[prog] : 0u;
    if (rd) { g_vu_known++; g_vu_read += rd - 1u < (unsigned)c_n ? rd - 1u : (unsigned)c_n; }
    else g_vu_read += (unsigned)c_n;          /* not known: counted as the whole window */
}
/* rtrig.txt poke=ADDR:VALUE (up to 8; VALUE hex, or a float when it has a '.'): written into guest memory at every
 * present while rtrig.txt says so - live experiments on the game's own state (diagnosis) */
static uint32_t g_poke[8][2];
static unsigned g_npoke;
/* The vertex program a draw runs. Xita's HLE takes it when a program is selected (xd3d_state.vs_program), but
 * the NV2A runs whatever is resident at the selected address when it draws - and DPL's effects load programs
 * (Effect Begin 0x264B80 -> LoadVertexShaderProgram) that the next draws run without a new select (decomp
 * session's static analysis). Counted per draw, always: the latched program is the resident one / is stale
 * (another loaded there since) / the resident one is gone (an overlapping load) / not a direct selection
 * (SetVertexShader). A stale one is replaced by the resident program, as the NV2A would run (rtrig.txt
 * vsfix=0 / DPL_VSFIX=0 at launch keeps the stale one; absent = the launch setting). On the console,
 * 2026-10-16: a tutorial frame drew 96 of its 308 draws stale - the detailed buildings (vs 00316B88) with the
 * low layer's program (00314840), the flat grey streets; resident, its buildings came back textured. */
static int g_vsfix = 1, g_vsfix_env = 1;
static unsigned g_vsl_f[4], g_vsl_p[4];   /* this frame, this stats period */
static char *g_cbuf;
static unsigned g_cbuf_n, g_census_n;
#define CBUF_CAP (512u << 10)
static int g_noclr, g_nodraw;           /* rtrig.txt noclr=1 / nodraw=1: skip every clear / draw (diagnosis) */
static int g_clrz = 1;                  /* rtrig.txt clrz=0: clears leave depth alone (diagnosis) */
static int g_clrlog;                    /* rtrig.txt clrlog=N: log the next N clears with frame and draw number */
static unsigned g_draw_lo, g_draw_hi = ~0u, g_draw_index;   /* rtrig.txt drawrange=A-B: only draws A..B-1 of a frame */
static unsigned g_frame;                /* the game's frame number at the last present */
/* rtrig.txt fxhook=0 turns it off: the decomp's effect store hook (DplEffectSetVector / DplEffectSetFloat, section 31)
 * logs a store of a non-finite or huge value into the light-set storage the garbage uploads come from (0x38AC2C,
 * 0x38AC4C, 0x38ACAC), at most once a frame: its caller and source, and the model's light component L (when the
 * caller is the per-draw light setter 0x268B47) with L+0x00..0x7F - is L itself already bad? */
typedef void (*dpl_effect_store_hook_fn)(const xctx *c, uint32_t dst, uint32_t ret, uint32_t src, const uint32_t v[4]);
uint32_t dpl_effect_store_light(const xctx *c, uint32_t ret) __attribute__((weak));
/* int dpl_fxhook = 0 (gxm8, the port's menu row FX STORE LOG; rtrig fxhook=1): the light-set investigation is closed
 * (r135), and the hook ran on every DplEffectSetVector / SetFloat store (r292: 0.52% of the draw-pass region) */
int dpl_fxhook = 0;
static int g_vplog;                       /* rtrig.txt vplog=N: log the render views' view-projection for N frames */
static int g_vtdump;                      /* rtrig.txt vtdump=1: every pair of the decomp's vcall tables to vtdump.txt (vt_dump_file) */
static uint32_t g_arena_serial0;          /* the record arena's serial [0x3E50A0] at the frame's start (xd3d_r_present) */
static void fx_store_hook(const xctx *c, uint32_t dst, uint32_t ret, uint32_t src, const uint32_t v[4])
{
    if (dst != 0x38AC2Cu && dst != 0x38AC4Cu && dst != 0x38ACACu) return;
    float f[4];
    memcpy(f, v, sizeof f);
    int bad = 0;
    for (unsigned k = 0; k < 4; ++k) if (!__builtin_isfinite(f[k]) || fabsf(f[k]) > 1e7f) bad = 1;
    if (!bad) return;
    static unsigned last = ~0u, logs;
    if (g_frame == last || logs >= 200) return;
    last = g_frame; ++logs;
    uint32_t L = dpl_effect_store_light ? dpl_effect_store_light(c, ret) : 0;
    RLOG("[fxstore] frame %u: %08X <- %g %g %g %g (%08X %08X %08X %08X), caller %08X, src %08X, light component L %08X\n",
         g_frame, dst, (double)f[0], (double)f[1], (double)f[2], (double)f[3], v[0], v[1], v[2], v[3], ret, src, L);
    if (L) {   /* who defined this L (decomp section 39's ring: fills by 0x25BCF0, definitions at allocation) */
        typedef struct { uint32_t L, frame, ret; } ring_ent;
        extern ring_ent dpl_lightfill_ring[64] __attribute__((weak));
        extern uint32_t dpl_lightfill_ring_pos __attribute__((weak));
        if (dpl_lightfill_ring) {
            int hit = -1;
            for (unsigned k = 0; k < 64; ++k) {                 /* newest first */
                unsigned e = (dpl_lightfill_ring_pos - 1u - k) & 63u;
                if (dpl_lightfill_ring[e].L == L) { hit = (int)e; break; }
            }
            if (hit < 0) RLOG("[fxstore]   L %08X: not in the last 64 fills / definitions (never defined this frame)\n", L);
            else RLOG("[fxstore]   L %08X: last defined in frame %u (now %u) by %08X%s\n", L, dpl_lightfill_ring[hit].frame, g_frame,
                      dpl_lightfill_ring[hit].ret, dpl_lightfill_ring[hit].ret == 0x0024D13Eu ? " (allocation)" :
                      dpl_lightfill_ring[hit].ret == 0x0024D0AFu ? " (clone)" : " (0x25BCF0 fill)");
        }
    }
    if (L)
        for (uint32_t o = 0; o < 0x80u; o += 0x10u) {
            float l[4]; uint32_t w[4] = { X_M32(L + o), X_M32(L + o + 4u), X_M32(L + o + 8u), X_M32(L + o + 12u) };
            memcpy(l, w, sizeof l);
            RLOG("[fxstore]   L+%02X: %g %g %g %g\n", o, (double)l[0], (double)l[1], (double)l[2], (double)l[3]);
        }
}
static float g_sx = 1.5f, g_sy = 544.0f / 480.0f;   /* guest back-buffer pixel -> display pixel */
static int g_ox, g_oy;                  /* display offset of the guest picture */
static float g_sx0, g_sy0;              /* the mapping without the letterbox crop */
static int g_ox0, g_oy0;
/* The letterbox crop (DPL_LETTERBOX, on unless =0): in game DPL draws a 16:9 picture letterboxed in its
 * 640x480 frame (viewport 0,60 640x360) - and 960x544 is 16:9, so that band is scaled to the whole screen
 * instead (1.5 x 1.51, the right shape) and the bars go. Decided per frame from the previous one: a frame
 * that sets a full-width letterboxed viewport switches the mapping for the next; menus keep the plain one. */
static int g_crop = 1;
/* The game's own frame (DPL_FBO, on unless =0): the back buffer's draws go to a 640x480 target of their own
 * (colour texture + depth/stencil renderbuffer), at the Xbox's resolution and the game's coordinates 1:1 -
 * clipped to the frame as on the NV2A (GXM does not clip to the viewport sideways), and ~40% fewer pixels
 * than the 960x544 display - then shown by one textured quad at present: 4:3 with side bars (DPL_ASPECT=43)
 * or stretched to the screen, the letterbox band cropped to the screen when the letterbox crop is on. The
 * prototype port's vitaGL backend shows surfaces the same way (nv2a_pb_vitagl.c). */
static int g_fbo_on = 1, g_aspect43;
/* The picture (dpl_menu.c "PICTURE", DPL_PICTURE=0/1/2 at launch; picture_set): 0 native - the target is the
 * display's 960x544 and the game's draws are mapped into it as without DPL_FBO (the letterbox band cropped to
 * the whole screen, other frames stretched), shown 1:1; 1 the 640x480 target, the band cropped at present
 * (scaled up); 2 the 640x480 target, 4:3 with the game's own bars. */
static int g_native, g_pic = -1;
static GLuint g_fbo, g_fbo_tex, g_fbo_rb;
static int g_tw = DISP_W, g_th = DISP_H;   /* the size of what the game's draws are mapped into */
static int g_th_rec = DISP_H;              /* gxm31b: g_th for the game thread (picture_mode); the render thread's g_th is a
                                              glow target's while one is bound (exec_target) */
static int g_lb_y, g_lb_h;              /* this frame's letterboxed viewport, 0 = none seen */
/* The render scale (dpl_menu.c "RENDER SCALE IN GAME / IN MENUS", native picture only): a frame is drawn into the
 * top-left W x H of the 960x544 target - the mapping above scaled - and present_frame stretches that part to the
 * screen, so the GPU shades fewer pixels. In-game frames (letterboxed, the pause menu not up) take the game scale,
 * the others (front-end menus, the pause menu) the menu one. DYNAMIC follows the render thread's wait in vglSwapBuffers (its display queue full: the GPU
 * behind), one step every 15 frames. g_vw/g_vh is the frame being recorded (game thread), g_rvw/g_rvh the one
 * being drawn (render thread, set by a record in order), the scissor's bounds. */
static const int k_rs_pct[5] = { 100, 90, 75, 67, 50 };
static int g_rs_game, g_rs_menu;        /* indices into k_rs_pct; game 5 = DYNAMIC */
static int g_rs_dyn;                    /* DYNAMIC's level now */
static int g_vw = DISP_W, g_vh = DISP_H, g_rvw = DISP_W, g_rvh = DISP_H;
static uint32_t g_rs_swap_us; static unsigned g_rs_swap_n;   /* render thread: the swap waits, for DYNAMIC */
static unsigned g_rs_steps[2];          /* DYNAMIC's steps down / up, for the stats line */
static int g_rs_class;                  /* the next frame: 0 in game, 1 a menu (not letterboxed), 2 the pause menu */
static int g_rs_state = -1;             /* the in-race manager's state id (0x93 racing), -1 not readable */
static unsigned g_stats_draws, g_stats_skipped, g_stats_tris;
/* where a draw call's time goes (microseconds since the last stats line): setup (programs, inputs),
 * attributes (index range, buffers), textures, state, uniforms, the vitaGL draw itself */
static uint64_t g_tp[6];
static uint64_t g_tq[3];                /* the attrs stage: record (ring + clear), index range, inputs */
static uint64_t g_tq_up; static unsigned g_up_draws, g_nodefer_draws;   /* the inputs of user-pointer / not deferred draws (made here) */
static uint64_t g_frame_us, g_present_us;   /* whole frames, and inside vglSwapBuffers */
static uint32_t g_frame_worst_us, g_frames_over150, g_frames_over300;   /* r388: the stats block's longest present-to-present gap, and how many were long */
/* r268 (the GPU-backend session measured sceKernelGetProcessTimeWide at 0.73 us a call: xd3d_r_draw's ~7 a draw were
 * ~3-3.5 ms a frame of the recording thread): one draw in TSAMPLE is timed (tim_), its stage times counted TSAMPLE
 * times - the 5 s lines keep their meaning, as averages */
#define TSAMPLE 8u
#define TP(i_) do { if (tim_) { uint64_t n_ = sceKernelGetProcessTimeWide(); g_tp[i_] += (n_ - tl_) * TSAMPLE; tl_ = n_; } } while (0)
static uint64_t g_stats_t0, g_stats_us;

/* ---- the render thread ---------------------------------------------------------------------------- *
 *
 * vitaGL runs on its own thread, pinned to core 2 (the vita-port skill's GL-worker pattern, KOTOR II's
 * gl_worker.c): the game's thread (core 0) does everything that reads guest memory - vertex conversion,
 * texture copies, the state, uniforms and indices of a draw - and writes it as one record into a command
 * ring; the render thread replays the records with the GL calls, in order, and presents. It runs at most a
 * frame behind (xd3d_r_present waits for the frame before). Every vitaGL call is made under g_vgl_lock: the
 * render thread takes it per record, the game thread for its own GPU allocations and frees (vitaGL's
 * sceClibMspace heap is not known to be thread-safe) and, with the ring drained, for the rare calls that
 * must return something (programs: rq_sync). DPL_RENDER_THREAD=0: every record runs at once, on the game
 * thread, as before. */
typedef void (*rq_fn)(uint8_t *payload);
#define RQ_SIZE (8u << 20)
static uint8_t *g_rq;
/* gxm/recside.inc item 3: rq_commit wakes the render thread every this many records (32 as before; it also wakes
 * every 2 ms by itself and at every present). 128 since gxm7 (g019: ~0.6 us a draw less on the recording thread
 * than 32, fps the same) */
int dpl_rq_wake_every = 128;
/* bytes written / consumed, monotonic (positions mod RQ_SIZE): each on its own cache line (the skill's
 * KOTOR II finding - a line both cores write turns every record into misses) */
static struct { uint32_t v; char pad[60]; } __attribute__((aligned(64))) g_rq_h, g_rq_t;
#define g_rq_head g_rq_h.v
#define g_rq_tail g_rq_t.v
static int g_rthread;                             /* the render thread is running */
static SceUID g_vgl_lock = -1, g_rq_wake = -1, g_rq_frame = -1;
static uint32_t g_rq_frames_sub, g_rq_frames_done; /* presents recorded / executed */
static uint32_t g_rq_pending;                /* records since the last wake */
static uint64_t g_rt_busy_us, g_rt_wait_us;  /* render thread: executing / waiting for the game (per stats period) */
static uint8_t *g_rq_inline;                 /* DPL_RENDER_THREAD=0 (or before the thread starts): one record */
static uint32_t g_rq_inline_cap;
static uint32_t g_rq_res;                    /* bytes reserved by the open record (rq_begin) */
static void vgl_lock(void) { if (g_vgl_lock >= 0) sceKernelLockMutex(g_vgl_lock, 1, NULL); }
static void vgl_unlock(void) { if (g_vgl_lock >= 0) sceKernelUnlockMutex(g_vgl_lock, 1); }

/* A record: [u32 bytes][u32 pad][rq_fn][payload]; bytes == 0 means "the rest of the ring is unused". */
#define RQ_HDR 16u
/* The draw-pass offload (dpl_offload.c): the moved passes run on the render thread, inside one ring record
 * (exec_region); the D3D calls they make record and execute at once there, in a buffer of its own (the game
 * thread may be using the ring meanwhile, g_rq_res included). */
static SceUID g_rt_tid;
static volatile int g_rt_region;             /* the render thread is inside exec_region */
static uint8_t *g_rq_direct;
static uint32_t g_rq_direct_cap;
static int rt_direct(void) { return g_rt_region && sceKernelGetThreadId() == g_rt_tid; }
/* The draw passes on a thread of their own (dpl_offload.c mode 3): that thread records into the ring as the game
 * thread does, while the game thread goes on (traversal, ticks). The ring has one producer: a record the game thread
 * makes while the region runs would interleave with the region's, so it waits for the region first (and says so
 * once - the decomp measured no such call between the hand-off and the joins). */
volatile int dpl_render_rg_busy;             /* dpl_offload.c: the region thread is running a region */
volatile int dpl_render_s_watch;             /* dpl_offload.c B3: the game thread's S window is open (rq_begin asks it) */
SceUID dpl_render_rg_tid;                    /* dpl_offload.c: that thread */
void dpl_offload_rg_join(const char *why) __attribute__((weak));
/* the region thread? Its TPIDRURO (xd3d.c's xd3d_rg_tp, set by dpl_offload.c's rg_entry) is one register read; the
 * thread id is a kernel call, and rq_begin asked it for every record the region thread made */
extern uint32_t xd3d_rg_tp __attribute__((weak));
static int rg_thread(void)
{
    if (&xd3d_rg_tp && xd3d_rg_tp) return xk_host_tp() == xd3d_rg_tp;
    return dpl_render_rg_tid && sceKernelGetThreadId() == dpl_render_rg_tid;
}
static void rg_guard(void)
{
    if (rg_thread() || !dpl_offload_rg_join) return;
    dpl_offload_rg_join("a ring record from another thread");
}
/* gxm/merge.inc (dpl_draw_merge): the draw record held open for the next draw to join (NULL none); every other ring
 * record commits it first */
static void *g_mg_open;
extern int dpl_draw_merge;
static void mg_flush(void);
static uint32_t g_rqfull_n[2], g_rqfull_us[2];   /* gxm58 D-POLL: rq_begin's full waits and their us, [0] the game's / others, [1] the region thread */
static uint32_t g_rq_tail_seen;              /* rq_begin's copy of the tail (below); gxm69: one for all who append (gxm/series.inc) */
static uint8_t *rq_begin(uint32_t payload)
{
    if (__builtin_expect(dpl_render_rg_busy | dpl_render_s_watch, 0)) rg_guard();   /* (B3: a record from S closes it) */
    uint32_t need = (RQ_HDR + payload + 15u) & ~15u;
    if (rt_direct()) {
        if (need > g_rq_direct_cap) { free(g_rq_direct); g_rq_direct_cap = need + 65536u; g_rq_direct = (uint8_t *)malloc(g_rq_direct_cap); }
        return g_rq_direct + RQ_HDR;
    }
    if (!g_rthread) {
        if (need > g_rq_inline_cap) { free(g_rq_inline); g_rq_inline_cap = need + 65536u; g_rq_inline = (uint8_t *)malloc(g_rq_inline_cap); }
        g_rq_res = need;
        return g_rq_inline + RQ_HDR;
    }
    if (g_mg_open) mg_flush();
    /* the consumer's tail as last read: it only moves forward, so an old value is safe (less room, never more);
     * read again only when it shows too little room - the tail's cache line is the render thread's, and reading it
     * for every record moved that line between the cores each time */
    for (;;) {
        uint32_t head = g_rq_head, tail = g_rq_tail_seen;
        uint32_t at = head % RQ_SIZE, room_end = RQ_SIZE - at;
        uint32_t want = need + (room_end < need ? room_end : 0);   /* a record never wraps: skip the end */
        /* gxm70: as a sum. A held record that grew (a series, DRAW MERGE) moves the head past what tail_seen was checked for; then
         * RQ_SIZE - (head - tail) wrapped below 0, read as "room", and the ring was never seen full again */
        if (head - tail + want + 16u > RQ_SIZE) tail = g_rq_tail_seen = __atomic_load_n(&g_rq_tail, __ATOMIC_ACQUIRE);
        if (head - tail + want + 16u <= RQ_SIZE) {
            if (room_end < need) {                  /* mark the end unused and start again at the front */
                *(uint32_t *)(g_rq + at) = 0;
                __atomic_store_n(&g_rq_head, head + room_end, __ATOMIC_RELEASE);   /* the marker before the move */
                at = 0;
            }
            g_rq_res = need;
            return g_rq + at + RQ_HDR;
        }
        const uint64_t w0_ = sceKernelGetProcessTimeWide();   /* gxm58 D-POLL: counted (the ring is full: a clock read is nothing here) */
        sceKernelSignalSema(g_rq_wake, 1);       /* full: let the render thread catch up */
        sceKernelDelayThread(200);
        {   const int k_ = rg_thread() ? 1 : 0;
            __atomic_add_fetch(&g_rqfull_n[k_], 1u, __ATOMIC_RELAXED);
            __atomic_add_fetch(&g_rqfull_us[k_], (uint32_t)(sceKernelGetProcessTimeWide() - w0_), __ATOMIC_RELAXED); }
    }
}
static void rq_commit(rq_fn fn)
{
    if (rt_direct()) { fn(g_rq_direct + RQ_HDR); return; }
    if (!g_rthread) { fn(g_rq_inline + RQ_HDR); return; }
    uint8_t *rec = g_rq + g_rq_head % RQ_SIZE;
    *(uint32_t *)rec = g_rq_res;
    memcpy(rec + 8, &fn, sizeof fn);
    __atomic_store_n(&g_rq_head, g_rq_head + g_rq_res, __ATOMIC_RELEASE);
    if (++g_rq_pending >= (dpl_rq_wake_every > 0 ? (unsigned)dpl_rq_wake_every : 1u)) { g_rq_pending = 0; sceKernelSignalSema(g_rq_wake, 1); }
}
#include "gxm/gxm_prof.inc"                 /* the render thread's time by record and by draw stage (dpl_gxm_prof) */
/* gxm62 RENDER THREAD SUB-SPLIT (profiler on only; research/gpu_subsplit_1127): exec_draw's setup and inputs stages in
 * parts, so the ~15 ms a frame of inputs and the ~9 ms of setup that R458 left unattributed have names.
 * - SAMPLED: every other draw GP_DRAW_BEGIN times (g_gp_sdraws even), i.e. 1 draw in 16. A Vita clock read costs ~1 us, so
 *   every mark on every draw would add ~10 us a draw to the thread being measured. The line prints the marks a timed draw
 *   and what they cost a draw on average.
 * - EXACT SUMS: a timed draw's parts go into g_sp_cur and are committed with their stage at its end (SP_SETUP_END after
 *   GP_T(GP_SETUP), SP_INPUTS_END after GP_T(GP_INPUTS)). The last part of each stage ends on GP_T's own clock read, so a
 *   stage's parts add up to its time on the same draws exactly. A draw that returns inside a stage commits nothing of that
 *   stage (the next timed draw clears g_sp_cur).
 * - The cache check is split by the path vc2_get took (the g_vc_* counters' change): already checked this frame, settled +
 *   samples agree, full hash agrees, changed, new.
 * - PROFILER OFF: g_sp_on is 0. Per draw: one store in SP_DRAW_BEGIN and one in SP_INPUTS_END; every SP site and the two
 *   stage ends are one load + a not-taken branch.
 * Parts. Setup: constants (psc / N14 / vsc copies), late inputs, setup_on_rt's texture key loop, program_for, the rest.
 * Inputs: the mode check + index scan, a stream's attr scan, guest_span, vc2_get's probe, its check, the input loop, the rest. */
enum { SP_CONST, SP_LATE, SP_KEY, SP_LOOKUP, SP_SREST,
       SP_SCAN, SP_ATTRS, SP_SPAN, SP_PROBE, SP_CHECK, SP_ILOOP, SP_IREST, SP_N };
enum { SPK_FAST, SPK_SAMPLE, SPK_HASH, SPK_CHANGED, SPK_NEW, SPK_N };   /* the check's paths (vc2_get's g_vc_* counters) */
static int g_sp_on;                          /* this draw is sub-split (render thread only) */
static uint64_t g_sp_last, g_sp_t0;          /* the last mark, the stage's start (the draw's own timed clock) */
static uint64_t g_sp_cur[SP_N], g_sp_cck[SPK_N]; static unsigned g_sp_cckn[SPK_N], g_sp_cmarks, g_sp_cstreams;   /* this draw's */
static uint64_t g_sp[SP_N], g_sp_stage[2], g_sp_ck[SPK_N];                         /* committed, since the last 5 s line */
static unsigned g_sp_ckn[SPK_N], g_sp_n[2], g_sp_marks, g_sp_streams;
#define SP_DRAW_BEGIN(gp_t_) do { g_sp_on = (gp_t_) != 0 && !(g_gp_sdraws & 1u); \
        if (g_sp_on) { g_sp_last = g_sp_t0 = (gp_t_); memset(g_sp_cur, 0, sizeof g_sp_cur); memset(g_sp_cck, 0, sizeof g_sp_cck); \
                       memset(g_sp_cckn, 0, sizeof g_sp_cckn); g_sp_cmarks = g_sp_cstreams = 0; } } while (0)
#define SP(k_) do { if (g_sp_on) { const uint64_t n_ = gp_now(); g_sp_cur[k_] += n_ - g_sp_last; g_sp_last = n_; g_sp_cmarks++; } } while (0)
#define SP_SETUP_END(gp_t_) do { if (g_sp_on) { g_sp_cur[SP_SREST] += (gp_t_) - g_sp_last; \
        for (unsigned k_ = SP_CONST; k_ <= SP_SREST; ++k_) g_sp[k_] += g_sp_cur[k_]; \
        g_sp_stage[0] += (gp_t_) - g_sp_t0; g_sp_n[0]++; g_sp_marks += g_sp_cmarks; g_sp_cmarks = 0; g_sp_last = g_sp_t0 = (gp_t_); } } while (0)
#define SP_INPUTS_END(gp_t_) do { if (g_sp_on) { g_sp_cur[SP_IREST] += (gp_t_) - g_sp_last; \
        for (unsigned k_ = SP_SCAN; k_ <= SP_IREST; ++k_) g_sp[k_] += g_sp_cur[k_]; \
        for (unsigned k_ = 0; k_ < SPK_N; ++k_) { g_sp_ck[k_] += g_sp_cck[k_]; g_sp_ckn[k_] += g_sp_cckn[k_]; } \
        g_sp_stage[1] += (gp_t_) - g_sp_t0; g_sp_n[1]++; g_sp_marks += g_sp_cmarks; g_sp_streams += g_sp_cstreams; } g_sp_on = 0; } while (0)
#include "gxm/recside.inc"                  /* the records' combiner constants: "the same as the last" (dedup) */
static int gl_init(void);
static volatile int g_rt_init;               /* the render thread's gl_init: 1 done, -1 failed */
static SceUID g_rt_tid = -1;                 /* the render thread (rq_call from it runs the call at once) */
static int render_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    g_rt_tid = sceKernelGetThreadId();
    xk_foreign_register();                        /* it runs the draw passes' guest code (modes 1 / 2) but owns no fibers */
    __atomic_store_n(&g_rt_init, gl_init() < 0 ? -1 : 1, __ATOMIC_RELEASE);
    for (;;) {
        uint64_t w0 = sceKernelGetProcessTimeWide();
        while (__atomic_load_n(&g_rq_head, __ATOMIC_ACQUIRE) == g_rq_tail) {
            SceUInt timeout = 2000;
            sceKernelWaitSema(g_rq_wake, 1, &timeout);
        }
        uint64_t w1 = sceKernelGetProcessTimeWide();
        g_rt_wait_us += w1 - w0;
        uint32_t head = __atomic_load_n(&g_rq_head, __ATOMIC_ACQUIRE);
        /* the no-vitaGL build's GPU layer (dpl/gxm) has a thread-safe heap and keeps GL on this thread: no lock a record */
        extern int xgl_no_lock __attribute__((weak));
        const int lk = !(&xgl_no_lock && xgl_no_lock);
        while (g_rq_tail != head) {
            uint8_t *rec = g_rq + g_rq_tail % RQ_SIZE;
            uint32_t bytes = *(uint32_t *)rec;
            if (!bytes) { __atomic_store_n(&g_rq_tail, g_rq_tail + (RQ_SIZE - g_rq_tail % RQ_SIZE), __ATOMIC_RELEASE); continue; }
            rq_fn fn; memcpy(&fn, rec + 8, sizeof fn);
            GP_REC_BEGIN();
            if (lk) vgl_lock();
            GP_REC_LOCKED();
            fn(rec + RQ_HDR);
            GP_REC_END(fn);
            if (lk) vgl_unlock();
            __atomic_store_n(&g_rq_tail, g_rq_tail + bytes, __ATOMIC_RELEASE);
        }
        g_rt_busy_us += sceKernelGetProcessTimeWide() - w1;
    }
    return 0;
}
/* A call that returns something (program builds): run on vitaGL's thread, in order with the draws, and
 * waited for - the skill's rule that every GL call comes from the thread that initialised vitaGL. */
typedef struct { void (*fn)(void *); void *arg; int *done; } rq_call_t;
static void rq_call_exec(uint8_t *pl)
{
    rq_call_t *c = (rq_call_t *)pl;
    c->fn(c->arg);
    __atomic_store_n(c->done, 1, __ATOMIC_RELEASE);
}
static void rq_call(void (*fn)(void *), void *arg)
{
    if (!g_rthread || sceKernelGetThreadId() == g_rt_tid) { fn(arg); return; }   /* on vitaGL's thread already: now */
    int done = 0;
    rq_call_t *c = (rq_call_t *)rq_begin(sizeof *c);
    c->fn = fn; c->arg = arg; c->done = &done;
    rq_commit(rq_call_exec);
    sceKernelSignalSema(g_rq_wake, 1);
    while (!__atomic_load_n(&done, __ATOMIC_ACQUIRE)) sceKernelDelayThread(50);
}
/* Every record so far executed (game thread): before a switch that changes which thread does what (setup_rt) */
static void rq_drain(void)
{
    if (!g_rthread || rt_direct()) return;       /* inside exec_region the ring is behind us: nothing to wait for */
    if (g_mg_open && (!dpl_render_rg_busy || rg_thread())) mg_flush();   /* gxm/merge.inc: a held draw (the region thread's stays its own) */
    sceKernelSignalSema(g_rq_wake, 1);
    while (__atomic_load_n(&g_rq_tail, __ATOMIC_ACQUIRE) != g_rq_head) sceKernelDelayThread(100);
}
/* The draw-pass offload's region (dpl_offload.c): fn(a copy of arg) on the render thread, in order with the
 * records before it, with g_rt_region set - the D3D calls it makes then record and run at once (rq_begin's
 * direct mode). The game thread waits for one with dpl_render_wait_region (sync mode, or the one before). */
typedef struct { void (*fn)(void *); uint32_t seq, bytes; } rregion_t;
static uint32_t g_region_seq, g_region_done;
static SceUID g_region_sema = -1;
static uint64_t g_region_us;                 /* the render thread inside regions, this stats period */
static void exec_region(uint8_t *pl)
{
    rregion_t *r = (rregion_t *)pl;
    uint64_t t0 = sceKernelGetProcessTimeWide();
    g_rt_region = 1;
    r->fn(pl + sizeof *r);
    g_rt_region = 0;
    g_region_us += sceKernelGetProcessTimeWide() - t0;
    __atomic_store_n(&g_region_done, r->seq, __ATOMIC_RELEASE);
    sceKernelSignalSema(g_region_sema, 1);
}
uint32_t dpl_render_post_region(void (*fn)(void *), const void *arg, uint32_t bytes)   /* game thread; 0: no render thread */
{
    if (!g_rthread || g_region_sema < 0) return 0;
    uint32_t seq = ++g_region_seq;
    rregion_t *r = (rregion_t *)rq_begin((uint32_t)sizeof *r + bytes);
    r->fn = fn; r->seq = seq; r->bytes = bytes;
    memcpy(r + 1, arg, bytes);
    rq_commit(exec_region);
    sceKernelSignalSema(g_rq_wake, 1);
    return seq;
}
void dpl_render_wait_region(uint32_t seq)       /* game thread: until region seq (and all before it) has run */
{
    if (!seq) return;
    while ((int32_t)(__atomic_load_n(&g_region_done, __ATOMIC_ACQUIRE) - seq) < 0) {
        SceUInt timeout = 5000;
        sceKernelWaitSema(g_region_sema, 1, &timeout);
    }
}
/* FREEZE REPORT (port, 12-24; dpl_freeze.inc): the ring's counters, read by the log thread. The render thread moves the tail only after a
 * record's function returned, so the record at the tail is the one it is inside: its function, as an offset to this one's address. */
void dpl_render_progress(uint32_t out[8])
{
    const uint32_t head = __atomic_load_n(&g_rq_head, __ATOMIC_ACQUIRE), tail = __atomic_load_n(&g_rq_tail, __ATOMIC_ACQUIRE);
    uint32_t fn = 0;
    if (head != tail) { const uint8_t *rec = g_rq + tail % RQ_SIZE; if (*(const uint32_t *)rec) memcpy(&fn, rec + 8, sizeof fn); }
    out[0] = g_frame; out[1] = __atomic_load_n(&g_rq_frames_sub, __ATOMIC_RELAXED); out[2] = __atomic_load_n(&g_rq_frames_done, __ATOMIC_RELAXED);
    out[3] = head; out[4] = tail; out[5] = fn ? fn - (uint32_t)(uintptr_t)dpl_render_progress : 0;
    out[6] = __atomic_load_n(&g_region_seq, __ATOMIC_RELAXED); out[7] = __atomic_load_n(&g_region_done, __ATOMIC_RELAXED);
}
uint32_t dpl_render_region_us(int reset) { uint32_t v = (uint32_t)g_region_us; if (reset) g_region_us = 0; return v; }
/* One draw as recorded on the game's thread (xd3d_r_draw) and replayed by exec_draw. Trailing the struct:
 * the vertex constants (c_n float4s), the 18 combiner constants, and for quad lists the rewritten indices. */
typedef struct {
    uint8_t kind, r;                 /* kind 1: a register value (v); 2: a float4 conversion; 3: the guest stream;
                                        4: a float4 conversion still to make (resolve_inputs, the render thread) */
    GLboolean norm;
    GLint size; GLenum type; GLsizei stride; uint32_t offset;
    GLuint vbo; const void *ptr; float v[4];
    uint32_t gaddr, gfmt; uint8_t stream;   /* kind 4: the stream's guest base (vertex 0), its D3DVSDT format */
} rattr_t;
typedef struct {
    uint8_t kind;                    /* 0: the fallback; 1: a texture */
    uint8_t init;                    /* (re)initialise the GXM texture: 1 linear 2 linear strided 3 swizzled 4 cube 5 movie YUV */
    uint8_t mipf;                    /* 0 leave, 1 disabled, 2 enabled */
    GLenum target; GLuint name;
    SceGxmTextureFormat gf; uint32_t w, h, mips, pitch;
    void *data, *palette, *movie;
    SceGxmTextureAddrMode ua, va; SceGxmTextureFilter mag, min;
    void *owner;                     /* tex_t: marked bad when the init fails */
    uint32_t log_data, log_fmt; uint8_t swapped;
    /* the request, captured on the game's thread (tex_request) and made on the render thread (bind_texture):
     * the header and its words, the stage's D3DTSS 0 1 3 4 5 (addressing U V, mag, min, mip), the palette's copy */
    uint8_t rq, rq_glr; uint32_t rq_h, rq_data, rq_format, rq_size, rq_ts[5]; void *rq_pal;   /* gxm31 rq_glr (SPEED BLUR +
                                        GLOW REAL): 1 + a target of ours, GLR_BB the game frame, 0 none */
} rtex_t;
typedef struct {
    int blend; GLenum bsrc, bdst, beq;
    int depth; GLenum dfunc; int dmask; uint32_t cmask;
    int cull; GLenum front;
    int stencil; GLenum sfunc; GLint sref; GLuint srmask; GLenum sop[3]; GLuint swmask;
    int vp[4]; float dr[2];
    float hp[2];                      /* gxm106: the viewport moved right / down by this many pixels (glr_half); 0 0 for every other draw */
    int zclip; float zc[2];           /* the NV2A depth clip (zclip_window): on, and xv_zc = (a, 1 / (b - a)) */
    int po; float pof, pou;           /* gxm23: the polygon offset for filled triangles, scaled (dpl_zbias); 0 0 0 when off */
    int two;                          /* gxm105: 0; 1 / 2: both faces in one draw, sop[] on the CCW / CW ones, on the others with the wrapping ops exchanged */
} rstate_t;
typedef struct {
    GLuint prog;
    uint8_t nattr, dkind;            /* dkind 0 arrays, 1 guest indices (vglBufferData), 2 quad indices (trailing) */
    /* gxm/recside.inc (dpl_rec_late): late = the inputs are made on the render thread (late_attributes) from these:
     * the VAF pointer, the program's inputs, the bound streams (mask), their Data words and strides; l_cur (after
     * attr[], not cleared) the current attribute registers of the program's inputs */
    uint8_t late, l_sbound;
    uint16_t l_inputs;
    uint32_t l_vaf, l_sdata[4], l_stride[4];
    rattr_t attr[16];
    float l_cur[16][4];
    rtex_t tex[4];
    rstate_t st;
    GLint u_c, u_psc, u_fog, u_fogp, u_rect, u_atest, u_zc;
    int c_n;
    float fog[4], fogp[4], rect[16], atest[4];
    GLenum mode; GLsizei n;
    const void *idx;
    uint32_t vsc_off, psc_off, qidx_off;
    uint8_t defer, indexed;          /* defer: kind 4 inputs to make (resolve_inputs) */
    uint32_t swap_rt;                /* gxm46: the stage swap setup_on_rt chose (atest_elide picks the same program without the test) */
    uint8_t lidx;                    /* gxm45 (gxm/recside.inc item 5): 1 the indices are the guest's at idx (dkind 2, none in the record);
                                      * 2 verify: copied as before, idx = the guest's, compared on the render thread */
    uint8_t psc_mode;                /* gxm/recside.inc: 0 no combiner block, 1 copied, 2 the same as the last copied */
    uint32_t vsva;                   /* the vertex program's address (garbcheck reports) */
    uint32_t first, vcount;          /* the vertex range's base (index base / start vertex), its count unindexed */
    /* setup_rt: the program is chosen on the render thread (setup_on_rt) from this key - the texture bits come
     * from the captured requests (tex[]); c_rec vertex constants were copied (the program's c_n, once known) */
    uint8_t setup_rt;
    uint16_t pidx;                   /* gxm58 B2: 1 + the draw's program's g_progs index (0: none) - its packed map (g_vu, REV 3),
                                      * set with prog / u_c from the same program. In setup_rt's padding: the record keeps its
                                      * size */
    uint32_t fnv, def, bgra, odd, at;
    int c_rec;
    /* vscdelta: rows [vsc_lo, vsc_lo + vsc_n) at vsc_off go into the render thread's copy (g_vsc_rt), which is what
     * is uploaded; vsccheck: the whole window (c_rec rows) follows at vchk_off */
    uint8_t vsc_delta;
    uint8_t vsc_tok_n;               /* gxm47 N14: token entries (xd3d_vtok_t) at vsc_tok_off, right after the vsc rows (0: none) */
    uint16_t vsc_lo, vsc_n;
    uint16_t hd;                     /* port (12-26) HD MODELS (gxm/hdswap.inc): 1 + our table's entry, 0 the game's draw. In vsc_n's padding: the record keeps its size */
    uint32_t vchk_off;
    uint32_t vsc_tok_off;            /* gxm47 N14 (0: none) */
    /* a deferred user-pointer draw (dpl_up_defer): stream 0's vertices [up_first, ...) copied at up_off (0: none) -
     * the caller's data is gone after the call, so resolve_inputs reads this copy instead of guest memory */
    uint32_t up_off, up_first;
} rdraw_t;
/* gxm61 LEAN CENSUS (R2 = gxm52's price; profiler on only; research/gpu_leancensus_1127). How often a record's blocks are
 * equal to the LAST record's (the last one this thread committed): the 4 texture requests (tex_request), the
 * state (state_capture + the decal-bias edit), the fog block (fog, fogp, rect, atest). That is what gxm52's lean capture
 * could skip AT MOST: its keys can only be stricter (P8 and glow stages are never "same" there, so a draw with one counts
 * as not the same here too; decal-bias draws are full in gxm52 and counted apart). Taken in runs of 1024 consecutive
 * records a 4096 (the copy kept for the compare is ~700 B a record), after XR_IDX and outside every XR part; the first
 * record of a run only primes the copy, taken before the commit (the record is the render thread's after it). Plain
 * counters of the record side, read and zeroed by the 5 s line.
 * PADDING (the coordinator's check): rtex_t has padding (uint8_t fields before 32-bit ones), and a member store may leave
 * a padding byte unspecified (C11 6.2.6.1p6), so its requests are compared FIELD BY FIELD (lc_tex_eq: every member). rstate_t
 * and the fog arrays have none (asserted below: every member 4 bytes), and the record's st .. end is memset before
 * state_capture fills it (xd3d_r_draw), so those are compared with memcmp. */
_Static_assert(sizeof(rstate_t) == 33u * 4u, "gxm61: rstate_t has padding or changed: compare it field by field");
_Static_assert(sizeof(float[4]) == 16u && sizeof(float[16]) == 64u, "gxm61: the fog block's arrays");
_Static_assert(sizeof(void *) != 4u || sizeof(rtex_t) == 116u, "gxm61: rtex_t changed: update lc_tex_eq (every member)");
static int lc_tex_eq(const rtex_t *a, const rtex_t *b)   /* gxm61: every member of rtex_t, no padding read */
{
    return a->kind == b->kind && a->init == b->init && a->mipf == b->mipf && a->target == b->target && a->name == b->name
        && a->gf == b->gf && a->w == b->w && a->h == b->h && a->mips == b->mips && a->pitch == b->pitch
        && a->data == b->data && a->palette == b->palette && a->movie == b->movie
        && a->ua == b->ua && a->va == b->va && a->mag == b->mag && a->min == b->min && a->owner == b->owner
        && a->log_data == b->log_data && a->log_fmt == b->log_fmt && a->swapped == b->swapped
        && a->rq == b->rq && a->rq_glr == b->rq_glr && a->rq_h == b->rq_h && a->rq_data == b->rq_data
        && a->rq_format == b->rq_format && a->rq_size == b->rq_size && !memcmp(a->rq_ts, b->rq_ts, sizeof a->rq_ts)
        && a->rq_pal == b->rq_pal;
}
static struct { rtex_t tex[4]; rstate_t st; float fog[4], fogp[4], rect[16], atest[4]; int ok; } g_lc_last;
static unsigned g_lc_seq, g_lc_n, g_lc_tex4, g_lc_st, g_lc_fx, g_lc_all, g_lc_stages, g_lc_stage_same, g_lc_never, g_lc_zb;
/* gxm65 LEAN CENSUS BY MATERIAL (XVP-2; research/gpu_xvp_1211; profiler on only): the same records as gxm61's, but "seen before"
 * instead of "equal to the last record": each block's value is looked up in a table of the values seen, of 256 and of 2048
 * (4 a set, the oldest goes), as an interned table would hold them. Values are 64-bit hashes of the members (no padding), so
 * nothing but the hash is kept. Same rules and same denominators as gxm61: a P8 / glow stage is never a hit, decal-bias draws
 * are apart. The tables start empty each 5 s period and only see the sampled records, so a rate is a LOWER bound of a table
 * kept for good. "distinct" = slots of the 2048 filled in the period (evictions after that are not counted). */
enum { LI_T4, LI_ST, LI_FX, LI_ALL, LI_STAGE, LI_N };
#define LI_SMALL 256u
#define LI_LARGE 2048u
static uint32_t g_li_s[LI_N][LI_SMALL], g_li_l[LI_N][LI_LARGE];
static unsigned g_li_hit[LI_N][2], g_li_fill[LI_N][2];
static int g_li_clear;                       /* set by the 5 s line, taken by the record side */
static inline void li_add(uint32_t h[2], uint32_t w)
{
    h[0] = (h[0] ^ w) * 0x01000193u; h[0] ^= h[0] >> 15;
    h[1] = (h[1] + w) * 0x9E3779B1u; h[1] ^= h[1] >> 13;
}
static void li_words(uint32_t h[2], const void *p, uint32_t bytes)
{
    for (uint32_t i = 0; i + 4u <= bytes; i += 4u) { uint32_t w; memcpy(&w, (const uint8_t *)p + i, 4); li_add(h, w); }
}
static void li_tex(uint32_t h[2], const rtex_t *a)   /* lc_tex_eq's members, every one */
{
    li_add(h, (uint32_t)a->kind | (uint32_t)a->init << 8 | (uint32_t)a->mipf << 16 | (uint32_t)a->swapped << 24);
    li_add(h, (uint32_t)a->rq | (uint32_t)a->rq_glr << 8);
    li_add(h, (uint32_t)a->target); li_add(h, a->name); li_add(h, (uint32_t)a->gf);
    li_add(h, a->w); li_add(h, a->h); li_add(h, a->mips); li_add(h, a->pitch);
    li_add(h, (uint32_t)(uintptr_t)a->data); li_add(h, (uint32_t)(uintptr_t)a->palette); li_add(h, (uint32_t)(uintptr_t)a->movie);
    li_add(h, (uint32_t)a->ua); li_add(h, (uint32_t)a->va); li_add(h, (uint32_t)a->mag); li_add(h, (uint32_t)a->min);
    li_add(h, (uint32_t)(uintptr_t)a->owner); li_add(h, a->log_data); li_add(h, a->log_fmt);
    li_add(h, a->rq_h); li_add(h, a->rq_data); li_add(h, a->rq_format); li_add(h, a->rq_size);
    li_words(h, a->rq_ts, sizeof a->rq_ts);
    li_add(h, (uint32_t)(uintptr_t)a->rq_pal);
}
static int li_set(uint32_t *t, uint32_t n, const uint32_t h[2], unsigned *fill)   /* 1: there; put in front either way */
{
    uint32_t *b = t + (h[0] & (n / 4u - 1u)) * 4u;
    const uint32_t tag = h[1] ? h[1] : 1u;
    unsigned w = 0;
    while (w < 3u && b[w] != tag) ++w;
    const int hit = b[w] == tag;
    if (!hit && !b[3]) ++*fill;
    for (; w; --w) b[w] = b[w - 1u];
    b[0] = tag;
    return hit;
}
static void li_look(unsigned k, const uint32_t h[2], int count)
{
    const int s = li_set(g_li_s[k], LI_SMALL, h, &g_li_fill[k][0]), l = li_set(g_li_l[k], LI_LARGE, h, &g_li_fill[k][1]);
    if (count) { g_li_hit[k][0] += (unsigned)s; g_li_hit[k][1] += (unsigned)l; }
}
static void li_record(const rdraw_t *d, int count, int zb)   /* count 0: a run's first record only goes into the tables, as gxm61's */
{
    if (__atomic_load_n(&g_li_clear, __ATOMIC_RELAXED)) {
        __atomic_store_n(&g_li_clear, 0, __ATOMIC_RELAXED);
        memset(g_li_s, 0, sizeof g_li_s); memset(g_li_l, 0, sizeof g_li_l); memset(g_li_fill, 0, sizeof g_li_fill);
    }
    uint32_t h4[2] = { 0x811C9DC5u, 0x1B873593u }, hs[2] = { 0x811C9DC5u, 0x1B873593u }, hf[2] = { 0x811C9DC5u, 0x1B873593u };
    int ok4 = 1;
    for (unsigned t = 0; t < 4; ++t) {
        const rtex_t *a = &d->tex[t];
        if (a->rq_pal != NULL || a->rq_glr != 0) { ok4 = 0; continue; }
        uint32_t h[2] = { 0x811C9DC5u, 0x1B873593u };
        li_tex(h, a);
        li_look(LI_STAGE, h, count);
        li_add(h4, h[0]); li_add(h4, h[1]);
    }
    li_words(hs, &d->st, sizeof d->st);
    li_words(hf, d->fog, sizeof d->fog); li_words(hf, d->fogp, sizeof d->fogp);
    li_words(hf, d->rect, sizeof d->rect); li_words(hf, d->atest, sizeof d->atest);
    if (ok4) li_look(LI_T4, h4, count);
    if (!zb) li_look(LI_ST, hs, count);
    li_look(LI_FX, hf, count);
    if (ok4 && !zb) { li_add(h4, hs[0]); li_add(h4, hs[1]); li_add(h4, hf[0]); li_add(h4, hf[1]); li_look(LI_ALL, h4, count); }
}

/* Texture names: made once at start-up on vitaGL's thread, handed out on the game's (glGenTextures is a
 * GL call, and a draw's texture needs its name when it is recorded). */
#define TEX_NAMES 12288                  /* up to one per stage per cached texture (tex_t); vitaGL has 16384 */
static GLuint g_tex_names[TEX_NAMES];
static unsigned g_tex_names_used;
static GLuint tex_name_take(void)
{
    if (g_tex_names_used >= TEX_NAMES) { RONCE("texture names used up (%u)\n", TEX_NAMES); return 0; }
    return g_tex_names[g_tex_names_used++];
}

/* Start vitaGL: on a render thread pinned to core 2 when it can be made, else (or with DPL_RENDER_THREAD=0)
 * here, on the game's thread. Returns gl_init's result. */
static int rq_start(void)
{
    const char *e = getenv("DPL_RENDER_THREAD");
    g_vgl_lock = sceKernelCreateMutex("dpl_vgl", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL);
    if (e && !atoi(e)) { RLOG("render thread off (DPL_RENDER_THREAD=0): the GPU layer on the game's thread\n"); return gl_init(); }
    SceUID blk = sceKernelAllocMemBlock("dpl_rq", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, RQ_SIZE, NULL);
    if (blk < 0 || sceKernelGetMemBlockBase(blk, (void **)&g_rq) < 0) { RLOG("render thread: no ring (0x%08X)\n", blk); return gl_init(); }
    g_rq_wake = sceKernelCreateSema("dpl_rq_wake", 0, 0, 1, NULL);
    g_rq_frame = sceKernelCreateSema("dpl_rq_frame", 0, 0, 1000, NULL);
    g_region_sema = sceKernelCreateSema("dpl_region", 0, 0, 1000, NULL);
    /* 1 MB of stack: the runtime shader compiler (libshacccg) runs on this thread */
    extern int dpl_cores_create(const char *, SceKernelThreadEntry, int, int, int) __attribute__((weak));   /* dpl_cores.c */
    SceUID t = dpl_cores_create ? dpl_cores_create("dpl_render", render_thread, 0x10000100, 1024 * 1024, 1 /* DPL_ROLE_RENDER */)
                                : sceKernelCreateThread("dpl_render", render_thread, 0x10000100, 1024 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (t < 0 || g_rq_wake < 0 || g_rq_frame < 0) { RLOG("render thread: create failed 0x%08X\n", t); return gl_init(); }
    g_rthread = 1;
    sceKernelStartThread(t, 0, NULL);
    while (!__atomic_load_n(&g_rt_init, __ATOMIC_ACQUIRE)) sceKernelDelayThread(1000);
    RLOG("render thread on %s: the GPU layer started there, the game's thread records (%u MB ring)\n",
         dpl_cores_create ? "the cores table's render core" : "core 2", RQ_SIZE >> 20);
    return g_rt_init < 0 ? -1 : 0;
}

/* ---- start-up ----------------------------------------------------------------------------------- */

/* vitaGL's start-up, on the thread that will make every GL call (the render thread, or the game's thread
 * with DPL_RENDER_THREAD=0) */
static void *g_init_arena;
static uint32_t g_init_bytes;
/* the game's frame target (DPL_FBO above), made on the render thread */
static void fbo_create(void)
{
    glGenTextures(1, &g_fbo_tex);
    glBindTexture(GL_TEXTURE_2D, g_fbo_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, g_tw, g_th, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &g_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_fbo_tex, 0);
    /* vitaGL gives a target stencil only with a depth-stencil renderbuffer attached (the minimap's circle
     * and much else use it) */
    glGenRenderbuffers(1, &g_fbo_rb);
    glBindRenderbuffer(GL_RENDERBUFFER, g_fbo_rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, g_tw, g_th);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, g_fbo_rb);
    glViewport(0, 0, g_tw, g_th);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glBindTexture(GL_TEXTURE_2D, g_fbo_tex);
    void *fp = vglGetTexDataPointer(GL_TEXTURE_2D);
    RLOG("game frame target %dx%d (FBO %u, texture %u at %p..%p): shown %s\n", g_tw, g_th, g_fbo, g_fbo_tex,
         fp, (uint8_t *)fp + g_tw * g_th * 4, g_native ? "1:1 (drawn at the display's resolution)" : g_aspect43 ? "4:3 with side bars" : "stretched to the screen");
}
/* The picture's target size and mapping (g_native above; no GL calls): the native one maps the game's 640x480
 * into the display's 960x544 - the frame after a letterboxed one crops the band to it (xd3d_r_present) - and the
 * 640x480 ones keep the game's coordinates 1:1, the crop or the 4:3 bars being present_frame's. */
static void picture_mode(int mode)
{
    if (mode < 0 || mode > 2) mode = 0;
    g_pic = mode; g_native = mode == 0; g_crop = mode != 2; g_aspect43 = mode == 2;
    g_tw = g_native ? DISP_W : 640; g_th = g_native ? DISP_H : 480;
    g_th_rec = g_th;                          /* gxm31b */
    if (g_native) { g_sx = (float)DISP_W / 640.0f; g_sy = (float)DISP_H / 480.0f; }
    else g_sx = g_sy = 1.0f;
    g_ox = g_oy = 0;
    g_sx0 = g_sx; g_sy0 = g_sy; g_ox0 = g_ox; g_oy0 = g_oy;
    g_vw = g_rvw = g_tw; g_vh = g_rvh = g_th;   /* the whole target shown (start-up, or the ring drained: picture_set) */
}
static void fbo_rebuild_rt(void *unused);
static void glr_leave(void);                /* gxm31 SPEED BLUR + GLOW REAL (below the hooks) */
/* The menu's PICTURE (game thread, at the frame boundary): the ring drained, then a target of the new size */
static void picture_set(int mode)
{
    if (!g_fbo_on || mode == g_pic) return;
    glr_leave();                              /* gxm32: no glow target left bound (the present closes one already) */
    rq_drain();
    int tw = g_tw, th = g_th_rec;             /* gxm32: the game thread's height */
    picture_mode(mode);
    if (g_tw != tw || g_th_rec != th) rq_call(fbo_rebuild_rt, NULL);
    g_lb_y = g_lb_h = 0;
    static const char *const nm[3] = { "native (drawn at 960x544, the letterbox band cropped to the screen)",
                                       "the 640x480 frame, its letterbox band cropped to the screen",
                                       "the 640x480 frame, 4:3 with the game's bars" };
    RLOG("picture: %s\n", nm[g_pic]);
}
static void gs_invalidate(void);
static void fbo_rebuild_rt(void *unused)     /* a new target size (picture_set): render thread, the ring drained */
{
    (void)unused;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &g_fbo); glDeleteRenderbuffers(1, &g_fbo_rb); glDeleteTextures(1, &g_fbo_tex);
    fbo_create();                             /* leaves the new target bound */
    gs_invalidate();
}
static int gl_init(void)
{
    void *arena = g_init_arena;
    uint32_t bytes = g_init_bytes;
    /* 16 MB left free for thread stacks and kernel objects (R480, BA381: was 32, 26.6 of it free in every log); the rest is vitaGL's (render targets, its
     * own buffers - the game's data stays in guest RAM). */
    /* vitaGL's init returns GL_TRUE only when it had to fall back to a smaller resolution; it has no
     * failure return (it stops in sceGxm if it can't start) */
    /* GXM's rings, as the prototype port sized them (its fb_present_vita.c; the THUG Vita port measured the
     * same): vertex 16 MB, fragment 2 MB, VDM 512 KB, parameter 32 MB, against defaults of 2 MB / 512 KB /
     * 128 KB / 16 MB. Every draw reserves its program's whole default uniform block (192 constants, 3 KB)
     * from the vertex ring, and a full ring makes sceGxm wait for the GPU mid-frame; a parameter buffer too
     * small for the geometry binned in a frame splits it into partial renders - the pause menu's 108
     * overlapping strips cost ~85 ms of GPU time a frame with the defaults. */
    vglSetVertexBufferSize(16 * 1024 * 1024);
    vglSetFragmentBufferSize(2 * 1024 * 1024);
    vglSetVDMBufferSize(512 * 1024);
    vglSetParamBufferSize(32 * 1024 * 1024);
    if (vglInitExtended(0x100000, DISP_W, DISP_H, 16 * 1024 * 1024, SCE_GXM_MULTISAMPLE_NONE))
        RLOG("GPU layer fell back to a smaller display resolution\n");
    extern int dpl_arena_blocks __attribute__((weak));   /* m3 (11-02): ARENA IN 1 MB BLOCKS (debug): 1 MB blocks, not mapped */
    const int blocks = &dpl_arena_blocks && dpl_arena_blocks;
    int err = blocks ? 0 : sceGxmMapMemory(arena, bytes, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE);
    if (err < 0) { RLOG("sceGxmMapMemory(guest RAM, %u MB) failed 0x%08X\n", bytes >> 20, err); return -1; }
    vglWaitVblankStart(GL_TRUE);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    g_on = 1;
    dpl_render_thread_init();
    if (g_fbo_on) fbo_create();
    RLOG("GPU layer up: %dx%d display, guest RAM %u MB %s at %p; GPU layer RAM free %u KB\n", DISP_W, DISP_H,
         bytes >> 20, blocks ? "NOT GPU-mapped" : "GPU-mapped", arena, (unsigned)(vglMemFree(VGL_MEM_RAM) >> 10));
    return 0;
}

int dpl_render_init(void *arena, uint32_t bytes)
{
    const char *e = getenv("DPL_RENDER");
    if (e && atoi(e) == 0) { RLOG("off (DPL_RENDER=0)\n"); return 0; }
    sceIoMkdir("ux0:data/shader_cache", 0777);
    e = getenv("DPL_ASPECT");
    g_aspect43 = e && atoi(e) == 43;
    e = getenv("DPL_LETTERBOX");
    if (e && atoi(e) == 0) g_crop = 0;
    e = getenv("DPL_FBO");
    if (e && atoi(e) == 0) g_fbo_on = 0;
    if (g_fbo_on) {                           /* the picture: DPL_PICTURE, else DPL_ASPECT=43 DPL_LETTERBOX=0 = the bars,
                                               * else native (the menu's PICTURE takes over from its first frame) */
        e = getenv("DPL_PICTURE");
        picture_mode(e ? atoi(e) : g_aspect43 && !g_crop ? 2 : g_aspect43 ? 1 : 0);
    } else {
        if (g_aspect43) { g_sx = g_sy = 544.0f / 480.0f; g_ox = (DISP_W - (int)(640 * g_sx)) / 2; }
        g_sx0 = g_sx; g_sy0 = g_sy; g_ox0 = g_ox; g_oy0 = g_oy;
    }
    e = getenv("DPL_VTX_DIRECT");
    if (e && atoi(e) == 1) g_float4_all = 0;
    e = getenv("DPL_VPCLIP");
    if (e && atoi(e) == 0) g_vpclip = g_vpclip_env = 0;
    e = getenv("DPL_WCLIP");
    g_wclip = g_wclip_env = e && atoi(e) == 1 ? 2 : 0;
    e = getenv("DPL_DEFER_TEX");
    if (e && atoi(e) == 0) g_defer_tex = g_defer_tex_env = 0;
    e = getenv("DPL_DEFER");
    if (e && atoi(e) == 0) g_defer_inputs = g_defer_env = 0;
    e = getenv("DPL_SETUP_RT");
    if (e && atoi(e) == 0) g_setup_rt = g_setup_rt_env = 0;
    e = getenv("DPL_VSC_DELTA");
    if (e && atoi(e) == 0) g_vsc_delta = g_vsc_delta_env = 0;
    e = getenv("DPL_VSFIX");
    if (e && atoi(e) == 0) g_vsfix = g_vsfix_env = 0;
    e = getenv("DPL_RLOG");
    g_rlog = e ? atoi(e) : 0;
    e = getenv("DPL_PSDBG");
    g_psdbg = e ? (uint32_t)atoi(e) : 0;
    g_init_arena = arena; g_init_bytes = bytes;
    return rq_start();                        /* vitaGL started on the render thread (or here: gl_init) */
}

/* ---- guest memory --------------------------------------------------------------------------------- */

/* Host pointer to guest [a, a + n) when it is one contiguous run of g_xram (always so for the physical
 * view 0x80000000 + pa, where the game's D3D resources live), else NULL. */
static void *guest_span(uint32_t a, uint32_t n)
{
    if (!n) n = 1;
    uint32_t first = a >> 12, last = (a + n - 1) >> 12;
    for (uint32_t p = first + 1; p <= last; ++p)
        if (g_xpt[p] != g_xpt[first] + ((p - first) << 12)) return NULL;
    return X_G(a);
}

/* ---- shaders and programs ------------------------------------------------------------------------- */

typedef struct {
    uint32_t vs_fnv, ps_va, bgra, swap, dbg, odd, at; /* key; swap: stages whose texture is sampled transposed; at: atest_key */
    GLuint prog;
    GLint u_c, u_psc, u_fog, u_fogp, u_atest, u_rect, u_zc;
    int c_n;                                  /* vertex constants declared and uploaded: c[0..c_n) (vs_trim) */
    int c_rd;                                 /* gxm50: of those, the slots the program reads (vs_rows_read; -1 not counted) */
    const dpl_vs_source *vs;                  /* (gxm58 B2 REV 3: the packed map is g_vu[this program's index], not in here) */
    int failed;
    uint8_t stand;                            /* gxm96: 1: its fields are today's (generic fog) program's until its own is compiled */
    void *job;                                /* ASYNC SHADER COMPILES: its sjob_t while the compile thread has it */
} program_t;

/* COMPILE SHADERS (R457, research/r457_prep_1122/GPU_INTERFACE_1122.txt): a program's key as the GPU layer's seen list keeps
 * it (ux0:data/shader_cache/<title>/seen1.bin, 36 B records = this + FNV-1a). program_t's key with the pixel shader as the
 * RESOLVED dpl_ps_sources entry's va and hash (not the guest's ps_def), so prog_texts finds it in the table without guest
 * memory. memset to 0 before filling. prog_texts builds both texts from it; xgl_seen_compile (dpl_shader_bootcompile)
 * calls it at boot through prog_texts_cb. */
typedef struct { uint32_t vs_fnv, ps_hash, ps_va, bgra, swap, dbg, odd, at; } prog_key_t;
#define PROG_KEY_VERSION 1   /* bump on ANY change to a field's meaning or to program_t's key */
_Static_assert(sizeof(prog_key_t) == 32, "prog_key_t changed: bump PROG_KEY_VERSION (see program_t)");
/* R457 (port, 11-22): the key version for vita/dpl_main.c's xgl_seen_load (a seen1.bin of another version starts
 * empty); PROG_KEY_VERSION stays the one source, here */
extern const uint32_t dpl_prog_key_version;
const uint32_t dpl_prog_key_version = PROG_KEY_VERSION;
/* what prog_texts learns on the way: c_n vs_trim's constants, c_rd vs_rows_read's (gxm58 2a: every build with an info),
 * pmode ps_text's stage modes (bits 0..3 projective, 4..7 read plain), wmask vs_wmask's oTn written with w; gxm58 B2: u_m /
 * u_map vs_remap's packing (u_m 0: not packed). The first four fields keep their places (COMPILE SHADERS gate (i)'s info_t). */
typedef struct { int c_n, c_rd; uint32_t pmode, wmask; int u_m; uint8_t u_map[192]; } prog_text_info_t;

#define MAX_PROGS 512
static program_t g_progs[MAX_PROGS];
/* gxm58 B2 REV 3 (the coordinator, 11-27): the packed maps are NOT in program_t. REV 2's inline map was 512 x 196 B of BSS,
 * and the ELF's BSS comes out of the GPU layer's pool 1 even with the switch OFF (pool 1 = the user RAM free at vglInit less
 * 32 MB). Now ONE block from the newlib heap: g_vu[i] is g_progs[i]'s map (m 0 = not packed), calloc'd at the first program
 * key with bit 29 (vs_remap_on: the first ON), so OFF costs no RAM. Program slots are never reused (g_nprogs only grows),
 * so calloc's zeroes stay right for the programs built before. A failed calloc: B2 off for the rest of the boot
 * (g_vu_state -1) with one [fail]; every later key has bit 29 0, so no program is packed without its map (R1). Only
 * program_for's thread calls vs_remap_on. */
typedef struct { uint8_t m; uint8_t map[192]; } vu_map_t;   /* m: vs_remap's M (<= c_n <= 192); map[K] = the window slot */
static vu_map_t *g_vu;
static int g_vu_state;                       /* 0 not tried, 1 the block is there, -1 its calloc failed (B2 off this boot) */
extern unsigned int _newlib_heap_size_user;  /* vita/dpl_main.c (56 MB) */
static int vs_remap_on(void)
{
    if (!dpl_vs_remap) return 0;
    if (__builtin_expect(g_vu_state == 0, 0)) {
        const size_t want = (size_t)MAX_PROGS * sizeof(vu_map_t), heap = (size_t)_newlib_heap_size_user;
        const struct mallinfo m0 = mallinfo();
        g_vu = (vu_map_t *)calloc(MAX_PROGS, sizeof(vu_map_t));
        g_vu_state = g_vu ? 1 : -1;
        const struct mallinfo m1 = mallinfo();
        const size_t f0 = heap > m0.uordblks ? heap - m0.uordblks : 0u, f1 = heap > m1.uordblks ? heap - m1.uordblks : 0u;
        if (g_vu)
            RLOG("VERTEX CONSTANTS PACKED (gxm58 REV 3): the map block, %u B for %u programs, from the newlib heap: free %u KB before, "
                 "%u KB after (in use %u KB of %u KB; taken from the system %u KB)\n", (unsigned)want, (unsigned)MAX_PROGS,
                 (unsigned)(f0 >> 10), (unsigned)(f1 >> 10), (unsigned)(m1.uordblks >> 10), (unsigned)(heap >> 10), (unsigned)(m1.arena >> 10));
        else
            RLOG("[fail] VERTEX CONSTANTS PACKED (gxm58 REV 3): no %u B for the map block (newlib heap: free %u KB of %u KB): packing stays OFF "
                 "this boot, programs build unpacked\n", (unsigned)want, (unsigned)(f0 >> 10), (unsigned)(heap >> 10));
    }
    return g_vu_state == 1;
}
static inline int prog_um(const program_t *p) { return g_vu ? g_vu[p - g_progs].m : 0; }   /* rows uploaded when packed; 0: the window */
/* gxm51 rev 3: each GL program's wclip mode (its key's dbg bits 24..25), set where the GL program is made (program_build,
 * the render thread; GL program names are never reused). BOUNDS DROP (bd_test) reads the draw's own entry, never
 * g_wclip_build (the program built LAST). By GL program, BD_PROGS (1024) entries. */
static uint8_t g_bd_wc[1024];
/* gxm99: by GL program: 1 = a WET_BIT program's own text (it reads the copy or the clouds in unit 1). A wet draw standing in with a dry program (program_stand) has 0 */
static uint8_t g_prog_wet[1024];
typedef struct { program_t *p; const dpl_vs_source *vs; const dpl_ps_source *ps; char *vtext, *ftext; } prog_build_t;
static void program_build(void *arg);
static unsigned g_nprogs;
/* setup_rt (rtrig.txt setuprt=0/1, DPL_SETUP_RT=0 at launch, the options menu): a draw's program is chosen on the
 * render thread (setup_on_rt) instead of the game's - the texture stages' formats, the program lookup and the
 * first pass over the inputs, ~5 ms of a city frame. The record then carries the vertex constants up to the most
 * any program of that vertex source keeps (g_src_cn, learned as its programs are built; all 192 until then).
 * Needs the deferred textures (their requests hold the formats) and the render thread. */
static uint8_t g_src_cn[256];               /* per vertex source: the most constants a program of it keeps, + 1 */
static unsigned g_setup_rt_trunc, g_setup_rt_failed;

static const dpl_vs_source *vs_source(uint32_t fnv)
{
    for (unsigned i = 0; i < dpl_vs_source_count; ++i) if (dpl_vs_sources[i].fnv == fnv) return &dpl_vs_sources[i];
    return NULL;
}
static uint32_t fnv1a(const uint8_t *p, unsigned n) { uint32_t h = 0x811C9DC5u; while (n--) { h ^= *p++; h *= 0x01000193u; } return h; }
static const dpl_ps_source *ps_source(uint32_t def)
{
    for (unsigned i = 0; i < dpl_ps_source_count; ++i) if (dpl_ps_sources[i].va == def) return &dpl_ps_sources[i];
    uint8_t buf[0xF0];
    x_guest_read(buf, def, sizeof buf);
    uint32_t h = fnv1a(buf, sizeof buf);
    for (unsigned i = 0; i < dpl_ps_source_count; ++i) if (dpl_ps_sources[i].hash == h) return &dpl_ps_sources[i];
    return NULL;
}

static GLuint compile(GLenum type, const char *src, const char *what)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024]; GLsizei n = 0;
        glGetShaderInfoLog(s, sizeof log, &n, log);
        RLOG("%s: compile failed: %.*s\n", what, (int)n, log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

/* NORMPACKED3 (D3DVSDT 0x16): x 11 bits, y 11 bits, z 10 bits, signed, in one dword - no GXM attribute format
 * has that. It is fed as two unsigned shorts (lo, hi) and unpacked here with exact float arithmetic. */
static const char k_np3[] =
    "float4 xv_np3(float2 u)\n"
    "{\n"
    "    float x = fmod(u.x, 2048.0);\n"
    "    float y = floor(u.x / 2048.0) + fmod(u.y, 64.0) * 32.0;\n"
    "    float z = floor(u.y / 64.0);\n"
    "    x = x >= 1024.0 ? x - 2048.0 : x;\n"
    "    y = y >= 1024.0 ? y - 2048.0 : y;\n"
    "    z = z >= 512.0 ? z - 1024.0 : z;\n"
    "    return float4(x / 1023.0, y / 1023.0, z / 511.0, 1.0);\n"
    "}\n";

/* Two shorts that came in as four bytes (setup_attributes: an odd offset), back to the shorts. */
static const char k_s16[] =
    "float4 xv_s16x2(float4 b)\n"
    "{\n"
    "    float x = b.x + b.y * 256.0, y = b.z + b.w * 256.0;\n"
    "    x = x >= 32768.0 ? x - 65536.0 : x;\n"
    "    y = y >= 32768.0 ? y - 65536.0 : y;\n"
    "    return float4(x, y, 0.0, 1.0);\n"
    "}\n";

/* The vertex program's source for one input layout: `vN = vN.zyxw;` for D3DCOLOR inputs (BGRA in memory,
 * bits 0..15 of `key`), `vN = xv_np3(vN.xy);` for NORMPACKED3 ones (bits 16..31), and `vN = xv_s16x2(vN);`
 * for short pairs read as bytes (bits 0..15 of `odd`; bits 16..31: normalized, / 32767). */
static char *vs_text(const dpl_vs_source *vs, uint32_t key, uint32_t odd, int wclip)
{
    const char *mark = strstr(vs->src, "//@BGRA@");
    size_t n = strlen(vs->src), k = 0;
    char *out = (char *)malloc(sizeof k_np3 + sizeof k_s16 + n + 16 * 80 + 1);
    if (key >> 16) { memcpy(out, k_np3, sizeof k_np3 - 1); k = sizeof k_np3 - 1; }
    if (odd) { memcpy(out + k, k_s16, sizeof k_s16 - 1); k += sizeof k_s16 - 1; }
    if (!mark) { memcpy(out + k, vs->src, n + 1); return out; }
    size_t head = (size_t)(mark - vs->src);
    memcpy(out + k, vs->src, head);
    k += head;
    for (int r = 0; r < 16; ++r) {
        if (key & (1u << r)) k += (size_t)sprintf(out + k, "v%d = v%d.zyxw; ", r, r);
        if (key & (0x10000u << r)) k += (size_t)sprintf(out + k, "v%d = xv_np3(v%d.xy); ", r, r);
        if (odd & (1u << r)) k += (size_t)sprintf(out + k, (odd & (0x10000u << r)) ? "v%d = xv_s16x2(v%d) * float4(1.0 / 32767.0, 1.0 / 32767.0, 1.0, 1.0); "
                                                                                   : "v%d = xv_s16x2(v%d); ", r, r);
    }
    memcpy(out + k, mark, n - head + 1);
    /* The w = 0 trap (the prototype port's note): DPL hides vertices by writing oPos.w = 0; clipped at exactly
     * 0 they came out as screen-sized flat triangles, so such a vertex is sent beyond the far plane. Only w = 0
     * (|w| < 1e-6): it was w < 0.001, which took in every vertex BEHIND the camera too (w < 0) - a ground
     * triangle reaching under a low camera had that corner pulled to the screen's centre past the far plane and
     * was cut away: the ground under the car went black whenever the camera looked level, and things close to
     * the camera became wedges converging on the centre. GXM clips w < 0 itself, as the NV2A does.
     * DPL_WCLIP=1: the old w < 0.001. */
    {   /* wclip (the key's dbg bits 24..25: program_for's g_wclip, from rtrig.txt wclip= / DPL_WCLIP; an argument since
         * R457: prog_texts never reads g_wclip_build): 0 |w| < 1e-6 hidden; 1 0 <= w < 0.001 hidden (w < 0 left to GXM's
         * clipping); 2 the old w < 0.001; 3 (never set) as 0 */
        static const char *const reps[3] = {
            "OUT.position = abs(oPos.w) < 1.0e-6 ? float4(0.0, 0.0, 2.0, 1.0) : float4(oPos.xy, oPos.z * 0.9999, oPos.w);",
            "OUT.position = (oPos.w >= 0.0 && oPos.w < 0.001) ? float4(0.0, 0.0, 2.0, 1.0) : float4(oPos.xy, oPos.z * 0.9999, oPos.w);",
            "OUT.position = oPos.w < 0.001 ? float4(0.0, 0.0, 2.0, 1.0) : float4(oPos.xy, oPos.z * 0.9999, oPos.w);" };
        const char *pat = "OUT.position = float4(oPos.xy, oPos.z * 0.9999, oPos.w);";
        const char *rep = reps[wclip >= 0 && wclip < 3 ? wclip : 0];
        char *q = strstr(out, pat);
        if (q) {
            size_t lp = strlen(pat), lr = strlen(rep), at = (size_t)(q - out), total = strlen(out);
            char *g = (char *)realloc(out, total + lr - lp + 1);
            if (g) { out = g; q = out + at; memmove(q + lr, q + lp, total - at - lp + 1); memcpy(q, rep, lr); }
        }
    }
    return out;
}

/* The constants as the prototype port had them, the whole register file: `uniform float4 c[192]`, indexed by
 * hardware slot, all of it uploaded. Xita's translator gives each program a window (c[N], C_BASE): with
 * that, the GPU saw zeros in the window's low slots on the console (the city's ambient light, lighting
 * scale and fog constants - a black city) though the right values were uploaded. Every `c[k]` becomes
 * `c[k + base]`, base = C_BASE + 96. */
static void vs_fullc(char **text, int base)
{
    char *s = *text;
    size_t n = strlen(s), cap = n + n / 4 + 64, o = 0;
    char *out = (char *)malloc(cap);
    if (!out) return;
    for (size_t i = 0; i < n;) {
        /* relative addressing - the skinned characters' bone matrices: `(a0 + N)`, a window index, three
         * times in each clamped c[...] - gets the same base (missing it stretched every character) */
        if (!strncmp(s + i, "(a0 + ", 6)) {
            size_t j = i + 6; int neg = 0, v = 0;
            if (s[j] == '-') { neg = 1; ++j; }
            if (s[j] >= '0' && s[j] <= '9') {
                while (s[j] >= '0' && s[j] <= '9') v = v * 10 + (s[j++] - '0');
                if (s[j] == ')') {
                    if (o + 32 >= cap) { cap *= 2; char *g = (char *)realloc(out, cap); if (!g) { free(out); return; } out = g; }
                    o += (size_t)sprintf(out + o, "(a0 + %d)", (neg ? -v : v) + base);
                    i = j + 1;
                    continue;
                }
            }
        }
        int ident_before = i > 0 && (s[i - 1] == '_' || (s[i - 1] >= 'a' && s[i - 1] <= 'z') || (s[i - 1] >= 'A' && s[i - 1] <= 'Z') || (s[i - 1] >= '0' && s[i - 1] <= '9'));
        if (s[i] == 'c' && s[i + 1] == '[' && !ident_before && s[i + 2] >= '0' && s[i + 2] <= '9') {
            size_t j = i + 2; int v = 0;
            while (s[j] >= '0' && s[j] <= '9') v = v * 10 + (s[j++] - '0');
            if (s[j] == ']') {
                int declared = i >= 15 && !strncmp(s + i - 15, "uniform float4 ", 15);
                if (o + 24 >= cap) { cap *= 2; char *g = (char *)realloc(out, cap); if (!g) { free(out); return; } out = g; }
                o += (size_t)sprintf(out + o, "c[%d]", declared ? 192 : v + base);
                i = j + 1;
                continue;
            }
        }
        if (o + 2 >= cap) { cap *= 2; char *g = (char *)realloc(out, cap); if (!g) { free(out); return; } out = g; }
        out[o++] = s[i++];
    }
    out[o] = 0;
    free(*text);
    *text = out;
}

static int replace1(char **s, const char *pat, const char *rep);
/* After vs_fullc: declare only c[0..n), n one past the highest hardware slot the program reads, and upload
 * that many - vitaGL copies a program's whole default uniform block into the GPU ring at every draw, and with
 * c[192] that was 3 KB a draw (a thousand draws a frame in the city). Indexing stays by hardware slot (a
 * window based at the program's lowest slot is what showed zeros on the console, see vs_fullc). Programs with
 * relative addressing (a0, the skinned characters' bones) can reach any slot and keep all 192.
 * DPL_VS_TRIM=0: every program declares 192. */
static int vs_trim(char **text, int dbg)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("DPL_VS_TRIM"); on = !(e && !atoi(e)); }
    if (!on || dbg) return 192;
    /* the code without its comments (blanked, same offsets): the translator's header comment says
     * "c[reg - C_BASE]" and "uniform float4 c[1]", which are not the program */
    size_t len = strlen(*text);
    char *code = (char *)malloc(len + 1);
    if (!code) return 192;
    memcpy(code, *text, len + 1);
    for (size_t i = 0; i < len; ++i) {
        if (code[i] == '/' && code[i + 1] == '/') { while (i < len && code[i] != '\n') code[i++] = ' '; }
        else if (code[i] == '/' && code[i + 1] == '*') {
            while (i < len && !(code[i] == '*' && code[i + 1] == '/')) code[i++] = ' ';
            if (i < len) { code[i] = ' '; if (i + 1 < len) code[++i] = ' '; }
        }
    }
    int mx = -1, keep = strstr(code, "(a0 + ") != NULL || strstr(code, "a0.x") != NULL;
    const char *decl_at = NULL;
    for (const char *s = code; !keep && (s = strstr(s, "c[")) != NULL; s += 2) {
        if (s > code && (s[-1] == '_' || (s[-1] >= 'a' && s[-1] <= 'z') || (s[-1] >= 'A' && s[-1] <= 'Z') || (s[-1] >= '0' && s[-1] <= '9'))) continue;
        if (s[2] < '0' || s[2] > '9') { keep = 1; break; }   /* an index that is not a constant: keep them all */
        int v = atoi(s + 2);
        if (s >= code + 15 && !strncmp(s - 15, "uniform float4 ", 15)) { decl_at = s - 15; continue; }
        if (v > mx && v < 192) mx = v;
    }
    int n = mx < 0 ? 1 : mx + 1;
    if (keep || n >= 192 || !decl_at || strncmp(decl_at, "uniform float4 c[192]", 21)) { free(code); return 192; }
    size_t at = (size_t)(decl_at - code);
    free(code);
    char decl[40];
    int dl = snprintf(decl, sizeof decl, "uniform float4 c[%d]", n);
    char *o = (char *)malloc(len - 21 + (size_t)dl + 1);
    if (!o) return 192;
    memcpy(o, *text, at); memcpy(o + at, decl, (size_t)dl); memcpy(o + at + dl, *text + at + 21, len - at - 21 + 1);
    free(*text); *text = o;
    return n;
}

/* gxm50: the distinct hardware slots c[k] (k < 192) the program text reads, comments blanked as in vs_trim; relative
 * addressing (a0) or an index that is not a number: every slot of the window (c_n) */
static int vs_rows_read(const char *text, int c_n)
{
    size_t len = strlen(text);
    char *code = (char *)malloc(len + 1);
    if (!code) return c_n;
    memcpy(code, text, len + 1);
    for (size_t i = 0; i < len; ++i) {
        if (code[i] == '/' && code[i + 1] == '/') { while (i < len && code[i] != '\n') code[i++] = ' '; }
        else if (code[i] == '/' && code[i + 1] == '*') {
            while (i < len && !(code[i] == '*' && code[i + 1] == '/')) code[i++] = ' ';
            if (i < len) { code[i] = ' '; if (i + 1 < len) code[++i] = ' '; }
        }
    }
    int all = strstr(code, "(a0 + ") != NULL || strstr(code, "a0.x") != NULL;
    uint32_t used[6] = { 0 };
    for (const char *s = code; !all && (s = strstr(s, "c[")) != NULL; s += 2) {
        if (s > code && (s[-1] == '_' || (s[-1] >= 'a' && s[-1] <= 'z') || (s[-1] >= 'A' && s[-1] <= 'Z') || (s[-1] >= '0' && s[-1] <= '9'))) continue;
        if (s >= code + 15 && !strncmp(s - 15, "uniform float4 ", 15)) continue;   /* the declaration */
        if (s[2] < '0' || s[2] > '9') { all = 1; break; }
        const int v = atoi(s + 2);
        if (v >= 0 && v < 192) used[v >> 5] |= 1u << (v & 31);
    }
    free(code);
    if (all) return c_n;
    int n = 0;
    for (unsigned w = 0; w < 6u; ++w) for (uint32_t x = used[w]; x; x &= x - 1u) ++n;
    return n;
}

/* gxm58 B2 (dpl_vs_remap, key dbg bit 29): a TRIMMED program's text renumbered to the slots it reads. Every `c[N]` in the
 * code (comments blanked, as vs_trim; an identifier's own `c[` and the declaration skipped, as vs_trim) becomes c[K], K = N's
 * rank among the slots read, and vs_trim's `uniform float4 c[n]` becomes c[M]; map[K] = N, ascending. Returns M; 0 = not
 * packed, the text untouched: no trimmed declaration (exactly once), relative addressing or an index that is not a number
 * (vs_trim keeps 192 then anyway), an index >= n, M >= n (nothing saved), or no memory. Pure: no globals, no logs. */
static int vs_remap(char **text, int n, uint8_t map[192])
{
    if (n <= 0 || n >= 192) return 0;
    const char *t = *text;
    const size_t len = strlen(t);
    char *code = (char *)malloc(len + 1);
    if (!code) return 0;
    memcpy(code, t, len + 1);
    for (size_t i = 0; i < len; ++i) {
        if (code[i] == '/' && code[i + 1] == '/') { while (i < len && code[i] != '\n') code[i++] = ' '; }
        else if (code[i] == '/' && code[i + 1] == '*') {
            while (i < len && !(code[i] == '*' && code[i + 1] == '/')) code[i++] = ' ';
            if (i < len) { code[i] = ' '; if (i + 1 < len) code[++i] = ' '; }
        }
    }
    char decl[40];
    snprintf(decl, sizeof decl, "uniform float4 c[%d]", n);
    const char *dp = strstr(code, decl);
    if (!dp || strstr(dp + 1, decl) || strstr(code, "(a0 + ") || strstr(code, "a0.x")) { free(code); return 0; }
    uint8_t used[192] = { 0 };
    for (const char *s = code; (s = strstr(s, "c[")) != NULL; s += 2) {
        if (s > code && (s[-1] == '_' || (s[-1] >= 'a' && s[-1] <= 'z') || (s[-1] >= 'A' && s[-1] <= 'Z') || (s[-1] >= '0' && s[-1] <= '9'))) continue;
        if (s >= code + 15 && !strncmp(s - 15, "uniform float4 ", 15)) continue;   /* the declaration */
        if (s[2] < '0' || s[2] > '9') { free(code); return 0; }
        const int v = atoi(s + 2);
        if (v < 0 || v >= n) { free(code); return 0; }
        used[v] = 1;
    }
    int rank[192], m = 0;
    for (int v = 0; v < n; ++v) if (used[v]) { rank[v] = m; map[m++] = (uint8_t)v; }
    if (m == 0 || m >= n) { free(code); return 0; }
    char *o = (char *)malloc(len + 1);       /* never longer: K <= N and M < n */
    if (!o) { free(code); return 0; }
    size_t w = 0, r = 0;
    for (const char *s = code; (s = strstr(s, "c[")) != NULL; s += 2) {
        const size_t at = (size_t)(s - code);
        if (s > code && (s[-1] == '_' || (s[-1] >= 'a' && s[-1] <= 'z') || (s[-1] >= 'A' && s[-1] <= 'Z') || (s[-1] >= '0' && s[-1] <= '9'))) continue;
        if (s >= code + 15 && !strncmp(s - 15, "uniform float4 ", 15)) {
            memcpy(o + w, t + r, at + 2 - r); w += at + 2 - r;
            w += (size_t)sprintf(o + w, "%d", m);
            r = at + 2; while (t[r] >= '0' && t[r] <= '9') ++r;
            continue;
        }
        memcpy(o + w, t + r, at + 2 - r); w += at + 2 - r;
        w += (size_t)sprintf(o + w, "%d", rank[atoi(s + 2)]);
        r = at + 2; while (t[r] >= '0' && t[r] <= '9') ++r;
    }
    memcpy(o + w, t + r, len - r + 1);
    free(code);
    free(*text); *text = o;
    return m;
}

/* vsdbg (rtrig.txt vsdbg=N, shown with the fragment programs' psdbg 2 view): what the vertex program's
 * colour output carries - 1 the ambient constant c[3] x4, 2 input v4 (DPL's normals), 3 input v12, 4 its
 * own colour result x4. Comparing them with a CPU run of the same program shows which input goes wrong. */
static void vs_debug(char **text, const dpl_vs_source *vs, unsigned vsdbg)
{
    /* 5: the vertex's w - green exactly 0, red 0 < w < 0.001, blue w < 0, magenta NaN or infinite, grey otherwise
     * (the giant flat triangles near traffic: which vertices DPL hides, and how) */
    static const char *const outs[] = { NULL, "OUT.color0 = float4(saturate(c[3].xyz * 4.0), 1.0);",
        "OUT.color0 = float4(v4.xyz, 1.0);", "OUT.color0 = float4(v12.xyz, 1.0);",
        "OUT.color0 = float4(saturate(oD0.xyz * 4.0), 1.0);",
        "OUT.color0 = (oPos.w != oPos.w || abs(oPos.w) > 1.0e30) ? float4(1.0, 0.0, 1.0, 1.0) : oPos.w == 0.0 ? float4(0.0, 1.0, 0.0, 1.0)"
        " : oPos.w < 0.0 ? float4(0.0, 0.0, 1.0, 1.0) : oPos.w < 0.001 ? float4(1.0, 0.0, 0.0, 1.0) : float4(0.3, 0.3, 0.3, 1.0);" };
    if (vsdbg >= 256 && vsdbg < 256 + 192) {            /* vsdbg=256+k: hardware constant c[k] as the GPU has it (x4) */
        char line[96];
        snprintf(line, sizeof line, "OUT.color0 = float4(saturate(abs(c[%u].xyz) * 4.0), 1.0);", vsdbg - 256 + 0);
        replace1(text, "OUT.color0 = oD0;", line);
        return;
    }
    if (!vsdbg || vsdbg >= sizeof outs / sizeof outs[0]) return;
    if ((vsdbg == 2 && !(vs->inputs & (1u << 4))) || (vsdbg == 3 && !(vs->inputs & (1u << 12)))) return;
    replace1(text, "OUT.color0 = oD0;", outs[vsdbg]);
}

/* The fragment program's source with the stages in `swap` sampling (v, u): the Xbox swizzle puts x in the
 * address's lowest bit, GXM's twiddle puts y there, so a swizzled texture is bound transposed (bind_texture)
 * and read with its coordinates swapped. Every fetch the translator writes is `tex2D(texN, IN.texcoordN.xy)`. */
/* Bits 4..7 of `swap` mark linear-texture stages: the NV2A addresses a linear texture with unnormalized,
 * texel coordinates (the movie quad's run 0..512, 0..480), GXM always with normalized ones, so those fetches
 * are scaled by xv_rect[N] = (1/width, 1/height). */
/* The fog factor the NV2A's fog unit gives the final combiner, from D3D's deferred fog states (xv_fogp =
 * mode, start, end, density): FOGENABLE off - 1 (no fog: the game's vertex programs still write oFog, and
 * the translator's default final combiner always blends toward the fog colour, which is black when the
 * game never set one); table mode NONE - the vertex program's oFog is the factor; EXP, EXP2, LINEAR -
 * oFog is the distance (as xemu's pgraph treats a vertex program's fog). */
static const char k_fogf[] =
    "float xv_fogf(float d, float4 p)\n"
    "{\n"
    "    if (p.x > 3.5) return 1.0;\n"
    "    if (p.x < 0.5) return saturate(d);\n"
    "    if (p.x < 1.5) return saturate(exp(-p.w * d));\n"
    "    if (p.x < 2.5) { float e = p.w * d; return saturate(exp(-e * e)); }\n"
    "    return saturate((p.z - d) / max(p.z - p.y, 0.000001));\n"
    "}\n"
    /* a PROJECT2D stage's coordinate (ps_text): the NV2A samples at xy / w. Our vertex programs start an
     * output at w = 0 where the NV2A's is 1, so w = 0 means one the program never wrote: xy as it is. */
    "float2 xv_p2(float4 c) { return c.w != 0.0 ? c.xy / c.w : c.xy; }\n";

/* Replace the first `pat` in the malloc'd string *s (grown as needed); 0 when it isn't there. */
static int replace1(char **s, const char *pat, const char *rep)
{
    char *q = strstr(*s, pat);
    if (!q) return 0;
    size_t at = (size_t)(q - *s), lp = strlen(pat), lr = strlen(rep), n = strlen(*s);
    if (lr > lp) { char *g = (char *)realloc(*s, n + lr - lp + 1); if (!g) return 0; *s = g; q = g + at; }
    memmove(q + lr, q + lp, n - at - lp + 1);
    memcpy(q, rep, lr);
    return 1;
}

/* `dbg` (DPL_PSDBG) swaps what the program returns: 1 texture 0, 2 vertex colour 0, 3 the combiners' r0
 * before fog, 4 the fog factor - for finding which input turns a draw black. */
/* The alpha test, decided when the program is built (atest_key) instead of by xv_atest at run time. The
 * translator's block tests (enable, func) per pixel and holds a `discard`; on the SGX a fragment program
 * that merely contains discard loses early depth test and hidden-surface removal for every draw, alpha test
 * on or not. Key 0: off (no block); 1..8: on with NV097 func key-1, the comparison written out (ALWAYS and
 * off build without discard). */
#define ATEST_GENERIC 0xFFu
#define ATEST_KILL 13u                      /* port (12-27): no alpha test, but D3D's ALPHAKILL on stage 0 (atest_kill): the texture's own alpha is asked, not the program's */
static uint32_t g_atv = 1;                  /* rtrig.txt atv=0: the translator's run-time alpha test */
/* FLAT LIGHTING (r270; the user: a flat base for our own lighting and shadows): the 3D draws' vertex colour RGB - the
 * game's baked shading (building shadows on the streets, the prelit blend), its sun / ambient / time-of-day tint - is
 * replaced by a constant brightness in the vertex program (alpha kept: fades, transparency). Key bits 9..10 of the
 * program's alpha-test key (per draw: z-enabled draws only, so the HUD and screen-space passes keep their colours).
 * int dpl_flat_light = 0: 0 off, 1..3 = 50 / 75 / 100 % (the pixel shaders' modulate scales differ). */
int dpl_flat_light = 0;
static inline __attribute__((always_inline)) uint32_t flat_key(void)   /* (gxm69: always inline, as it was) */
{
    const int f = dpl_flat_light;
    /* r273: game frames only (g_rs_class 0) - the user, r271: the front-end menu's video and its text came out at 50 %
     * too (z-enabled draws there as well); the pause menu (2) keeps its colours too */
    return f > 0 && f <= 3 && xd3d_state.z_enable && g_rs_class == 0 ? (uint32_t)f << 9 : 0u;
}
#define RAIN_PART 1
#include "gxm/rain.inc"                    /* gxm97: which draws are wet ground, or the rain's sky */
#define WHEEL_PART 1
#include "gxm/wheel.inc"                   /* gxm100: where the wheels are (the game thread, at the present) */
/* gxm93: the wet bits of a draw (wet_class), else 0. The recording thread, after DrawRun's store */
static inline __attribute__((always_inline)) uint32_t wet_key(uint32_t vs_va, uint32_t def)
{
    const uint32_t mat = dpl_draw_mat;             /* 0 with the rows OFF: this one test */
    return __builtin_expect(mat < 0x80000000u, 1) ? 0u : wet_class(mat, vs_va, def);
}
#define CARENV_PART 1
#include "gxm/carenv.inc"                  /* port (12-26) CAR REFLECTIONS: the key bit */
/* gxm96: the draw's fog mode as key bits (the states xd3d_r_draw puts into fogp, read the same way) */
static inline __attribute__((always_inline)) uint32_t fog_key(void)
{
    if (!dpl_fog_key) return 0u;
    const unsigned k = !xd3d_render_state(0x5C) ? 2u : xd3d_render_state(0x5D) - 1u < 3u ? 0u : 1u;
    g_fk_n[k]++;
    return k << 16;
}
/* port (12-27, research/port_alphakill_1227; GitHub issue 1: the steering wheel stood on a black square): D3D's ALPHAKILL (texture stage state 11, 4 = on): a texture
 * point with alpha 0 is not drawn, also with the alpha test off. The game turns it on for many materials whose pictures have no such points; `discard` costs the SGX its early
 * depth test, so only the cars' insides ask for it (pixel program 313380, opaque, DXT1: its picture has empty points around the wheel). */
static inline __attribute__((always_inline)) int atest_kill(void)
{
    if (__builtin_expect(xd3d_state.ps_def != 0x00313380u, 1)) return 0;
    const uint32_t h = xd3d_state.texture[0];
    return !xd3d_state.alpha_blend && h && X_FMT_FORMAT(X_M32(h + 12)) == 0x0Cu && xd3d_texture_state(0, 11) == 4u;
}
static inline __attribute__((always_inline)) uint32_t atest_key(void)
{
    if (!g_atv) return ATEST_GENERIC;
    uint32_t at = xd3d_alpha_test();        /* ref | func << 8 | enable << 16 */
    return (at >> 16) & 1 ? 1u + ((at >> 8) & 7) : atest_kill() ? ATEST_KILL : 0u;
}
static void ps_alpha_test(char **text, uint32_t key)
{
    if (key == ATEST_GENERIC) return;
    static const char head[] = "    if (xv_atest.z > 0.5) {", tail[] = "        if (!pass_) discard;\n    }\n";
    char *a = strstr(*text, head), *b = a ? strstr(a, tail) : NULL;
    if (!a || !b) return;
    b += sizeof tail - 1;
    static const char *const test[8] = {
        "    discard;\n",                                                      /* NEVER */
        "    if (!(saturate(out_a) < xv_atest.x)) discard;\n",                 /* LESS */
        "    if (!(abs(saturate(out_a) - xv_atest.x) < 0.002)) discard;\n",    /* EQUAL */
        "    if (!(saturate(out_a) <= xv_atest.x)) discard;\n",                /* LEQUAL */
        "    if (!(saturate(out_a) > xv_atest.x)) discard;\n",                 /* GREATER */
        "    if (!(abs(saturate(out_a) - xv_atest.x) >= 0.002)) discard;\n",   /* NOTEQUAL */
        "    if (!(saturate(out_a) >= xv_atest.x)) discard;\n",                /* GEQUAL */
        "" };                                                                  /* ALWAYS */
    /* the kill (12-27): a half and not 0, because the filter gives every step between an empty point (black) and a full one, and "> 0" leaves a black outline a point wide */
    const char *rep = key == 0 ? "" : key == ATEST_KILL ? "    if (!(t0.a > 0.5)) discard;\n" : test[(key - 1) & 7];
    size_t lead = (size_t)(a - *text), rl = strlen(rep), rest = strlen(b);
    char *o = (char *)malloc(lead + rl + rest + 1);
    memcpy(o, *text, lead); memcpy(o + lead, rep, rl); memcpy(o + lead + rl, b, rest + 1);
    free(*text); *text = o;
}

/* The zclip variant of a vertex program (zclip_window): z/w in [a, b] stretched over [0, 1], so GXM's own
 * near / far clipping removes what the NV2A's depth clip would; xv_zc = (a, 1 / (b - a)). The 0.9999 stays
 * on z alone, so the depth range state_capture sets gives every pixel the depth the plain program would. */
static int vs_zclip(char **text)
{
    if (!replace1(text, "oPos.z * 0.9999, oPos.w)", "(oPos.z * 0.9999 - xv_zc.x * oPos.w) * xv_zc.y, oPos.w)")) return 0;
    char *m = strstr(*text, "VertOut main(");
    char *e = m ? strchr(m, ')') : NULL;
    if (!e) return 0;
    static const char add[] = ", uniform float4 xv_zc";
    size_t at = (size_t)(e - *text), n = strlen(*text), la = sizeof add - 1;
    char *o = (char *)malloc(n + la + 1);
    if (!o) return 0;
    memcpy(o, *text, at); memcpy(o + at, add, la); memcpy(o + at + la, *text + at, n - at + 1);
    free(*text); *text = o;
    return 1;
}

static char *ps_text(const dpl_ps_source *ps, uint32_t swap, uint32_t dbg, uint32_t at, uint32_t pmask, uint32_t *pmode)
{
    size_t n = strlen(ps->src);
    char *out = (char *)malloc(sizeof k_fogf + n + 1);
    memcpy(out, k_fogf, sizeof k_fogf - 1);
    memcpy(out + sizeof k_fogf - 1, ps->src, n + 1);
    ps_alpha_test(&out, at);
    for (int t = 0; t < 4; ++t) {
        char pat[48], rep[80], mode[24];
        snprintf(pat, sizeof pat, "tex2D(tex%d, IN.texcoord%d.xy)", t, t);
        /* PROJECT2D (the translator's header line names each stage's mode): xy / w, as the NV2A - the player's
         * headlight is a texture projected onto the world (ps 0x3130B0's stage 2, vs 0x316B88 writes all of
         * oT2), and read at xy it fell outside its 64x64 spot: no light from the player's car */
        snprintf(mode, sizeof mode, "t%d:PROJECT2D", t);
        const int p2d = strstr(ps->src, mode) != NULL && !(swap & (0x100u << t));
        const int proj = p2d && ((pmask >> t) & 1u);       /* gxm18: only where the vertex program writes oTt's w */
        if (p2d) *pmode |= proj ? 1u << t : 0x10u << t;     /* bits 0..3 projective, 4..7 read plain */
        if (swap & (0x100u << t)) {                         /* a cube map: the whole coordinate (stage_cube) */
            char decl[32], cdecl[32];
            snprintf(decl, sizeof decl, "uniform sampler2D tex%d", t);
            snprintf(cdecl, sizeof cdecl, "uniform samplerCUBE tex%d", t);
            replace1(&out, decl, cdecl);
            snprintf(rep, sizeof rep, "texCUBE(tex%d, IN.texcoord%d.xyz)", t, t);
        } else if (swap & (1u << t))
            snprintf(rep, sizeof rep, proj ? "tex2D(tex%d, xv_p2(IN.texcoord%d).yx)" : "tex2D(tex%d, IN.texcoord%d.yx)", t, t);
        else if (swap & (0x10u << t))
            snprintf(rep, sizeof rep, proj ? "tex2D(tex%d, xv_p2(IN.texcoord%d) * xv_rect[%d].xy)" : "tex2D(tex%d, IN.texcoord%d.xy * xv_rect[%d].xy)", t, t, t);
        else if (proj)
            snprintf(rep, sizeof rep, "tex2D(tex%d, xv_p2(IN.texcoord%d))", t, t);
        else
            continue;
        replace1(&out, pat, rep);                           /* one fetch per stage in the translator's output */
    }
    replace1(&out, "saturate(IN.fog)", "xv_fogf(IN.fog, xv_fogp)");
    /* 5, 6: the raw fog value / vertex colour red: fraction, green: below 0, blue: NaN (x != x) */
    static const char *const dbg_out[] = { NULL, "return float4(t0.rgb, 1.0);", "return float4(v0.rgb, 1.0);",
                                           "return float4(saturate(r0.rgb), 1.0);", "return float4(fog.aaa, 1.0);",
                                           "return float4(frac(IN.fog), IN.fog < 0.0 ? 1.0 : 0.0, IN.fog != IN.fog ? 1.0 : 0.0, 1.0);",
                                           "return float4(frac(IN.color0.r), IN.color0.r < 0.0 ? 1.0 : 0.0, IN.color0.r != IN.color0.r ? 1.0 : 0.0, 1.0);",
                                           /* 7: texture 0's alpha (the cars' paint mask); 8: the second vertex colour (DPL's distance haze) */
                                           "return float4(t0.aaa, 1.0);", "return float4(saturate(IN.color1.rgb), 1.0);",
                                           /* 9 / 10 / 11: textures 1, 2, 3 (the cars: reflection cube, paint's second palette) */
                                           "return float4(t1.rgb, 1.0);", "return float4(t2.rgb, 1.0);", "return float4(t3.rgb, 1.0);",
                                           /* 12: texture 1's coordinate as a direction (the reflection vector); 13: it is
                                            * NaN (red), huge or infinite (green), zero (blue) */
                                           "return float4(normalize(IN.texcoord1.xyz) * 0.5 + 0.5, 1.0);",
                                           "return float4(any(IN.texcoord1.xyz != IN.texcoord1.xyz) ? 1.0 : 0.0, "
                                           "any(abs(IN.texcoord1.xyz) > 1.0e6) ? 1.0 : 0.0, dot(IN.texcoord1.xyz, IN.texcoord1.xyz) < 1.0e-12 ? 1.0 : 0.0, 1.0);" };
    if (dbg && dbg < sizeof dbg_out / sizeof dbg_out[0])
        replace1(&out, "return saturate(float4(out_rgb, out_a));", dbg_out[dbg]);
    replace1(&out, "float4 main(VertOut IN", (swap & 0xF0u) ? "float4 main(VertOut IN, uniform float4 xv_fogp, uniform float4 xv_rect[4]"
                                                             : "float4 main(VertOut IN, uniform float4 xv_fogp");
    return out;
}

/* ASYNC SHADER COMPILES (`int dpl_shader_async = 1;`, menu; Halo CE Vita's HALO_SHADER_ASYNC): a program whose
 * shaders are in neither the eboot's shader pack nor the cache is compiled on a helper thread (core 3) into the cache
 * (xgl_shader_compile_cache) and its draws are skipped until then - a compile is 0.2-0.4 s on the Vita, and the frame
 * stopped for it. The first lookup after the compile builds the program from the cache file as before. 0: compiled at
 * once (the frame waits). GPU layer builds only (xgl_shader_*); the vitaGL build compiles at once. */
int dpl_shader_async = 1;
extern int xgl_shader_cached(int vertex, const char *src, unsigned len) __attribute__((weak));
extern int xgl_shader_compile_cache(int vertex, const char *src, unsigned len) __attribute__((weak));
typedef struct { char *vtext, *ftext; const dpl_vs_source *vs; const dpl_ps_source *ps; uint8_t need_v, need_f;
                 int state; uint64_t t0, us; } sjob_t;     /* state (atomic): 0 queued, 1 compiled, 2 failed */
#define SJOB_RING 64
static sjob_t *g_sjob_q[SJOB_RING];
static unsigned g_sjob_head, g_sjob_tail;         /* head: producers' (under g_sjob_lock); tail: the compile thread's */
static SceUID g_sjob_lock = -1, g_sjob_sema = -1, g_sjob_thread = -1;
static unsigned g_sjob_queued, g_sjob_done, g_sjob_failed, g_sjob_waits;
static unsigned g_sjob_built;                     /* R483 (port): jobs the compile thread has finished, good or failed (it writes; the present reads) */
static int sjob_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    for (;;) {
        if (sceKernelWaitSema(g_sjob_sema, 1, NULL) < 0) { sceKernelDelayThread(10000); continue; }
        sjob_t *j = g_sjob_q[g_sjob_tail % SJOB_RING];
        __atomic_add_fetch(&g_sjob_tail, 1u, __ATOMIC_RELEASE);
        const uint64_t t0 = sceKernelGetProcessTimeWide();
        /* port (12-26): looked up once more: a job before this one may have made the same text meanwhile (8 of 126 on a first start) */
        const int ok = (!j->need_v || xgl_shader_cached(1, j->vtext, (unsigned)strlen(j->vtext)) || xgl_shader_compile_cache(1, j->vtext, (unsigned)strlen(j->vtext)))
                    && (!j->need_f || xgl_shader_cached(0, j->ftext, (unsigned)strlen(j->ftext)) || xgl_shader_compile_cache(0, j->ftext, (unsigned)strlen(j->ftext)));
        j->us = sceKernelGetProcessTimeWide() - t0;
        __atomic_store_n(&j->state, ok ? 1 : 2, __ATOMIC_RELEASE);
        __atomic_add_fetch(&g_sjob_built, 1u, __ATOMIC_RELEASE);   /* after the last touch of j: the render thread may free it now */
    }
    return 0;
}
/* the job to the compile thread; 0 when it can't take it (no thread, the ring full): the caller compiles at once */
static int sjob_queue(sjob_t *j)
{
    static int made;                          /* port (12-26): 0 not tried, 1 being made, 2 there, 3 none: the render thread queues too now (fx_shaders) */
    int was = 0;
    if (__atomic_load_n(&made, __ATOMIC_ACQUIRE) == 2) was = 2;
    else if (__atomic_compare_exchange_n(&made, &was, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        g_sjob_lock = sceKernelCreateMutex("dpl_sjob", 0, 0, NULL);
        g_sjob_sema = sceKernelCreateSema("dpl_sjob", 0, 0, SJOB_RING, NULL);
        /* 1 MB of stack: libshacccg, as on the render thread; below the default priority (the WMA decoder shares core 3) */
        extern int dpl_cores_create(const char *, SceKernelThreadEntry, int, int, int) __attribute__((weak));   /* dpl_cores.c */
        SceUID t = g_sjob_lock < 0 || g_sjob_sema < 0 ? -1
                 : dpl_cores_create ? dpl_cores_create("dpl_shaders", sjob_thread, 0x10000100 + 20, 1024 * 1024, 2 /* DPL_ROLE_HELPER */)
                 : sceKernelCreateThread("dpl_shaders", sjob_thread, 0x10000100 + 20, 1024 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
        if (t < 0 || sceKernelStartThread(t, 0, NULL) < 0) {
            RLOG("[fail] ASYNC SHADER COMPILES: no compile thread (0x%08X, lock 0x%08X, sema 0x%08X): shaders compiled at once\n",
                 (unsigned)t, (unsigned)g_sjob_lock, (unsigned)g_sjob_sema);
            __atomic_store_n(&made, 3, __ATOMIC_RELEASE);
            return 0;
        }
        g_sjob_thread = t;
        RLOG("ASYNC SHADER COMPILES: compile thread started\n");
        __atomic_store_n(&made, 2, __ATOMIC_RELEASE);
        was = 2;
    }
    while (was == 1) { sceKernelDelayThread(500); was = __atomic_load_n(&made, __ATOMIC_ACQUIRE); }   /* the other thread is making it */
    if (was != 2) return 0;
    sceKernelLockMutex(g_sjob_lock, 1, NULL);
    const int room = g_sjob_head - __atomic_load_n(&g_sjob_tail, __ATOMIC_ACQUIRE) < SJOB_RING;
    if (room) { g_sjob_q[g_sjob_head % SJOB_RING] = j; g_sjob_head++; g_sjob_queued++; }
    sceKernelUnlockMutex(g_sjob_lock, 1);
    if (!room) return 0;
    sceKernelSignalSema(g_sjob_sema, 1);
    return 1;
}

/* R483 (port, the user 12-23: "whenever shaders are building, have a row on top under our fps ... with the fps toggle on or off"): the row's text for one
 * present, "" none. left = jobs waiting or being compiled; for 60 presents after the last one SHADERS READY. The compiles only: programs made at once on
 * the render thread stop the frame and cannot be announced. */
static void shader_note(unsigned left, unsigned *linger, char *out, unsigned cap)
{
    if (left) { *linger = 60; snprintf(out, cap, "BUILDING SHADERS: %u LEFT", left); }
    else if (*linger) { --*linger; snprintf(out, cap, "SHADERS READY"); }
    else out[0] = 0;
}

/* port (12-26, the user: "it froze instead of compiling dynamicly"): the shaders of our own effects (rain, snow, marks, spray, the cars' mirror, the road's
 * copy, glow / speed blur) by the compile thread too. Before, compile() made them on the render thread, and it waited there behind every program the same
 * switch had queued: 10.9 s at the first rain, 3.7 s at the first snow. 1: compile() now (they are in the pack or the cache, or can't be made in the
 * background: then as before); 0: not yet, the effect stays out of this frame. Render thread only; s = one per pair of texts. */
typedef struct { sjob_t *j; uint8_t ready; } fxsh_t;
static int fx_wait(const fxsh_t *s) { return s->j && !__atomic_load_n(&s->j->state, __ATOMIC_ACQUIRE); }   /* 1: its job is not done */
static int fx_shaders(fxsh_t *s, const char *v, const char *f, const char *what)
{
    if (s->ready) return 1;
    if (!dpl_shader_async || !xgl_shader_cached || !xgl_shader_compile_cache) return s->ready = 1;
    if (s->j) {
        if (fx_wait(s)) return 0;
        sjob_t *const j = s->j;
        if (j->state == 1) { g_sjob_done++; RLOG("%s: shaders compiled in the background in %u ms\n", what, (unsigned)(j->us / 1000)); }
        else { g_sjob_failed++; RLOG("[fail] %s: the background compile of its shaders failed: tried once more at once\n", what); }
        free(j->vtext); free(j->ftext); free(j);
        s->j = NULL;
        return s->ready = 1;                  /* done, whatever the cache says (a full card keeps no file): never queued again */
    }
    const int nv = !xgl_shader_cached(1, v, (unsigned)strlen(v)), nf = !xgl_shader_cached(0, f, (unsigned)strlen(f));
    if (!nv && !nf) return s->ready = 1;
    sjob_t *j = (sjob_t *)calloc(1, sizeof *j);
    if (j) {
        j->vtext = strdup(v); j->ftext = strdup(f); j->need_v = (uint8_t)nv; j->need_f = (uint8_t)nf; j->t0 = sceKernelGetProcessTimeWide();
        if (j->vtext && j->ftext && sjob_queue(j)) { s->j = j; RLOG("%s: its shaders are compiled in the background, not drawn until then\n", what); return 0; }
        free(j->vtext); free(j->ftext); free(j);
    }
    if (j && g_sjob_thread >= 0) return 0;    /* the ring is full (the thread is there, so it empties): asked again at the next frame */
    return s->ready = 1;
}

static void program_finish(program_t *p, prog_build_t *b, uint64_t t0, const char *how);

/* a program waiting on its job: NULL until the compile thread is done, then built from the cache (program_finish) */
static program_t *program_job_done(program_t *p)
{
    sjob_t *j = p->job;
    if (j->state == 3 && g_sjob_head - __atomic_load_n(&g_sjob_tail, __ATOMIC_ACQUIRE) < SJOB_RING - 8u) {   /* gxm96: held back while the ring was full (never seen by the compile thread) */
        j->state = 0;
        if (!sjob_queue(j)) j->state = 3;
    }
    const int st = __atomic_load_n(&j->state, __ATOMIC_ACQUIRE);
    if (st == 0 || st == 3) { if (p->stand) return p; g_sjob_waits++; return NULL; }
    p->job = NULL;
    program_t *r = NULL;
    const program_t was = *p;                  /* gxm96: the stand-in's fields */
    if (p->stand) { p->stand = 0; p->failed = 1; }
    if (st == 1) {
        g_sjob_done++;
        prog_build_t b = { p, j->vs, j->ps, j->vtext, j->ftext };
        char how[48];
        snprintf(how, sizeof how, ", compiled in the background in %u ms", (unsigned)(j->us / 1000));
        program_finish(p, &b, j->t0, how);
        if (!p->failed) r = p;
    } else {
        g_sjob_failed++;
        RLOG("[fail] program vs %08X + ps %08X: its background compile failed (the program's draws are skipped)\n", j->vs->va, j->ps->va);
    }
    if (!r && was.stand) { *p = was; p->job = NULL; r = p; RLOG("[fail] %s: vs %08X + ps %08X stays with today's program\n", p->at & CAR_BIT ? "CAR REFLECTIONS" : p->at & WET_BIT ? "WET GROUND + RAIN" : (p->at & 0xFFu) == ATEST_KILL ? "ALPHA KILL" : "FOG KEYED", j->vs->va, j->ps->va); }   /* gxm96: the same picture; gxm99: dry */
    free(j->vtext); free(j->ftext); free(j);
    return r;
}

/* gxm18: the texture coordinates whose w the vertex program text writes (bit n: oTn) - an assignment to the whole
 * register (oTn = ...) or through a write mask with w (or a); the declaration's float4(0.0, 0.0, 0.0, 0.0) start is not
 * a write. Conservative: a compound assignment counts, and so would anything else that writes oTn's w. 10-30 scan of
 * dpl_shaders_gen.c: 5 of 33 programs (0x3158F8 / 0x316110 / 0x316810 / 0x316B88 the headlight: oT2 and oT3.w;
 * 0x31A4E0: oT2). */
static int vw_id(char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }
static uint32_t vs_wmask(const char *s)
{
    uint32_t m = 0;
    for (const char *p = strstr(s, "oT"); p; p = strstr(p + 2, "oT")) {
        if (p > s && vw_id(p[-1])) continue;
        if (p[2] < '0' || p[2] > '3' || vw_id(p[3])) continue;
        const char *q = p + 3;
        int w = 1;                                    /* no mask: the whole register */
        if (*q == '.') {
            w = 0;
            for (++q; *q && strchr("xyzwrgba", *q); ++q) if (*q == 'w' || *q == 'a') w = 1;
        }
        while (*q == ' ' || *q == '\t') ++q;
        if (*q && strchr("+-*/", *q) && q[1] == '=') ++q;   /* += -= *= /= */
        if (*q != '=' || q[1] == '=') continue;       /* read, not written */
        {   /* the declaration (w = 0). gxm21: the length was 29, one past the text, so it never matched: r372-r386 counted every declared oTn as written */
            static const char decl[] = "= float4(0.0, 0.0, 0.0, 0.0)";
            if (!strncmp(q, decl, sizeof decl - 1u)) continue;
        }
        if (w) m |= 1u << (p[2] - '0');
    }
    return m;
}

/* COMPILE SHADERS: the pixel shader of a key - the table only (by va, then by hash), never guest memory */
static const dpl_ps_source *ps_source_key(uint32_t va, uint32_t hash)
{
    for (unsigned i = 0; i < dpl_ps_source_count; ++i) if (dpl_ps_sources[i].va == va) return &dpl_ps_sources[i];
    for (unsigned i = 0; i < dpl_ps_source_count; ++i) if (dpl_ps_sources[i].hash == hash) return &dpl_ps_sources[i];
    return NULL;
}

/* gxm93 WET ROAD: the two texts of a WET_BIT key. The constants are the program's own (before vs_fullc): c[16..19] = local -> world, c[0] the eye, c[20..22] =
 * local -> clip, c[11] the normal's unpacking; all are read already, so nothing more is uploaded. r2 = the scaled position, written once (slot 00). */
static int wet_vs(char **vt)
{
    return replace1(vt, "    OUT.texcoord1 = float4(0.0, 0.0, 0.0, 1.0);\n",
        "    {   // xv wet road: the mirrored view direction, projected; z = the eye's height over the point (large on a wall)\n"
        "        float3 wp = r2.x * c[16].xyz + r2.y * c[17].xyz + r2.z * c[18].xyz + r2.w * c[19].xyz - c[0].xyz;\n"
        "        float3 wr = float3(wp.x, -wp.y, wp.z);\n"
        "        float4 wq = dot(wr, c[16].xyz) * c[20] + dot(wr, c[17].xyz) * c[21] + dot(wr, c[18].xyz) * c[22];\n"
        "        float wn = ((v4.x - c[11].y) * c[16].y + (v4.y - c[11].y) * c[17].y + (v4.z - c[11].y) * c[18].y) * c[11].w;\n"
        "        OUT.texcoord1 = float4(0.5 * (wq.x + wq.w), 0.5 * (wq.w - wq.y), max(-wp.y, 0.0) + saturate((0.8 - wn) * 10.0) * 1000.0, wq.w);\n"
        "    }\n");
}
static int wet_ps(char **ft)
{
    return replace1(ft, "    float4 texcoord2   : TEXCOORD2;\n", "    float4 texcoord1   : TEXCOORD1;\n    float4 texcoord2   : TEXCOORD2;\n")
        && replace1(ft, "uniform sampler2D tex2,", "uniform sampler2D tex1, uniform sampler2D tex2,")
        && replace1(ft, "    return saturate(float4(out_rgb, out_a));\n",
        "    {   // xv wet road: the last frame's small copy, mirrored and stretched; gloss = texture 0's alpha\n"
        "        float ww = max(IN.texcoord1.w, 0.001);\n"
        "        float2 wu = IN.texcoord1.xy / ww;\n"
        "        float wk = t0.a * saturate(1.1 - 1.2 * IN.texcoord1.z / ww) * saturate(wu.y * 12.0) * xv_fogcolor.w;\n"   /* gxm94: 0.5 LIGHT, 1.0 STRONG */
        "        float3 wm = tex2D(tex1, wu).rgb * 0.6 + tex2D(tex1, wu - float2(0.0, 0.06)).rgb * 0.4;\n"
        "        out_rgb += FA * wm * wk;\n"
        "    }\n"
        "    return saturate(float4(out_rgb, out_a));\n");
}
#define CARENV_PART 2
#include "gxm/carenv.inc"                  /* port (12-26) CAR REFLECTIONS: the two texts */
#define RAIN_PART 2
#include "gxm/rain.inc"                    /* gxm97: the wet ground's and the overcast sky's texts */
/* COMPILE SHADERS: a program's two shader texts from its key alone (program_for's text building, moved here whole): malloc'd
 * (the caller frees both), no GL, no global writes (reads: the tables; gxm58: the key's bit 29 packs (vs_remap); vs_trim's
 * DPL_VS_TRIM, latched once). wclip comes from the key (dbg bits 24..25), not g_wclip_build. RLOGs as before (flat
 * lighting's [fail], no zclip variant). 0 ok; -1 no vertex source for vs_fnv, -2 no pixel source (*vtext / *ftext NULL). */
static int prog_texts(const prog_key_t *k, char **vtext, char **ftext, prog_text_info_t *info)
{
    *vtext = NULL; *ftext = NULL;
    const dpl_vs_source *vs = vs_source(k->vs_fnv);
    const dpl_ps_source *ps = ps_source_key(k->ps_va, k->ps_hash);
    if (!vs) return -1;
    if (!ps) return -2;
    const uint32_t dbg = k->dbg, swap = k->swap;
    uint32_t at = k->at;
    char *vt = vs_text(vs, k->bgra, k->odd, (int)((dbg >> 24) & 3u));
    vs_debug(&vt, vs, (dbg >> 8) & 0xFFFFu);
    {   /* FLAT LIGHTING (flat_key, key bits 9..10): the colour's RGB constant, its alpha the game's */
        const uint32_t fl = (at >> 9) & 3u;
        if (fl) {
            static const char *const k_flat[4] = { NULL, "OUT.color0 = float4(0.5, 0.5, 0.5, saturate(oD0.a));",
                                                   "OUT.color0 = float4(0.75, 0.75, 0.75, saturate(oD0.a));",
                                                   "OUT.color0 = float4(1.0, 1.0, 1.0, saturate(oD0.a));" };
            if (!replace1(&vt, "OUT.color0 = oD0;", k_flat[fl]) && !strstr(vt, "OUT.color0 = float4("))
                RLOG("[fail] flat lighting: vs %08X has no 'OUT.color0 = oD0;' line, its colours stay\n", vs->va);
            /* (a constant colour output, e.g. 0x317670 / 0x3191B0's black: no shading to take away) */
        }
    }
    if ((dbg >> 27) & 1u) {                      /* the NV2A clamps the colour outputs (vs_colour_clamp) */
        (void)replace1(&vt, "OUT.color0 = oD0;", "OUT.color0 = saturate(oD0);");
        (void)replace1(&vt, "OUT.color1 = oD1;", "OUT.color1 = saturate(oD1);");
    }
    const int wet = (at & WET_BIT) != 0u;   /* gxm93; gxm97: the pairs wet_class names */
    if ((at & CAR_BIT) && !car_vs(&vt, vs->c_base)) RLOG("[fail] CAR REFLECTIONS: vs %08X has no line for its mirrored view\n", vs->va);   /* port (12-26) */
    const uint32_t wat = at;
    if (wet && !(at & WET_OLD ? wet_vs(&vt) : wet_vs2(&vt, vs->va, vs->c_base, at))) RLOG("[fail] ROAD REFLECTIONS: vs %08X has no line for its mirrored coordinate: the road stays dry\n", vs->va);
    vs_fullc(&vt, vs->c_base + 96);
    const int c_rd = info ? vs_rows_read(vt, 192) : -1;   /* gxm50 (before the trim); gxm58 2a: every build, not profiler-on only */
    const int c_n = vs_trim(&vt, (int)(((dbg >> 8) & 0xFFFFu) | ((dbg >> 26) & 1u)));   /* nonzero: all 192 */
    if ((at & 0x100u) && !vs_zclip(&vt)) RLOG("vs %08X: no zclip variant (its position line is not the usual one)\n", vs->va);
    uint8_t umap[192];
    const int u_m = ((dbg >> 29) & 1u) ? vs_remap(&vt, c_n, umap) : 0;   /* gxm58 B2: the packed text (key bit 29), the last edit */
    at &= 0xFFu;                                 /* bit 8 (the zclip variant) is in the key only */
    /* gxm18: which PROJECT2D stages read xy / w (all with dpl_proj_written 0, as r336) */
    const uint32_t wm = vs_wmask(vt), pmask = ((dbg >> 28) & 1u) ? wm : 0xFu;
    uint32_t pmode = 0;
    char *ft = ps_text(ps, swap, dbg & 0xFF, at, pmask, &pmode);
    if (wet && ft && !(dbg & 0xFFu) && !(wat & WET_OLD ? wet_ps(&ft) : wet_ps2(&ft, wat, vs->va == WET_SKY_VA ? 1 : vs->va == 0x00316B88u ? 2 : 0))) RLOG("[fail] ROAD REFLECTIONS: ps %08X: an edit did not apply\n", ps->va);   /* gxm93 */
    if ((k->at & CAR_BIT) && ft && !(dbg & 0xFFu) && !car_ps(&ft)) RLOG("[fail] CAR REFLECTIONS: ps %08X: an edit did not apply\n", ps->va);   /* port (12-26) */
    if ((k->at & FOG_KEYS) && ft && strstr(ft, "xv_fogf(IN.fog, xv_fogp)")   /* gxm96: (a program without fog has no such line) */
        && !replace1(&ft, "xv_fogf(IN.fog, xv_fogp)", k->at & FOG_OFF ? "1.0" : "saturate(IN.fog)")) RLOG("[fail] FOG KEYED: ps %08X: the edit did not apply\n", ps->va);
    if (((dbg >> 30) & 1u) && ft) {              /* gxm92 PIXEL SHADERS FAST: the tag line first (its own hash; compiled fast) */
        const size_t tl = sizeof k_ps_fast_tag - 1u, fl = strlen(ft);
        char *t = (char *)malloc(tl + fl + 1u);
        if (t) { memcpy(t, k_ps_fast_tag, tl); memcpy(t + tl, ft, fl + 1u); free(ft); ft = t; }
        else RLOG("[fail] PIXEL SHADERS FAST: no memory for ps %08X's tagged text: compiled at full precision\n", ps->va);
    }
    if (info) {
        info->c_n = c_n; info->c_rd = c_rd; info->pmode = pmode; info->wmask = wm;
        info->u_m = u_m; if (u_m) memcpy(info->u_map, umap, (size_t)u_m);   /* gxm58 B2 */
    }
    *vtext = vt; *ftext = ft;
    return 0;
}

/* COMPILE SHADERS: xgl_seen_compile's texts callback (the GPU layer frees both texts): a seen record's 32-byte key */
int prog_texts_cb(const void *key32, char **v, char **f);
int prog_texts_cb(const void *key32, char **v, char **f)
{
    prog_key_t k;
    memcpy(&k, key32, sizeof k);                 /* (a record in the GPU's buffer: no alignment assumed) */
    if (!(k.dbg & 0xFFFFFFu))                    /* gxm58 B2 (R3): the set this boot draws with, packed or not, from any record */
        k.dbg = (k.dbg & ~(1u << 29)) | (uint32_t)(dpl_vs_remap != 0) << 29;
    if (!(k.dbg & 0xFFFFFFu))                    /* gxm92: the pixel set this boot draws with (bit 30), as program_for keys it */
        k.dbg = (k.dbg & ~(1u << 30)) | (uint32_t)(dpl_ps_fastprec != 0 && !(k.swap & 0xF0u)) << 30;
    /* gxm96: a record from before the fog bits: the city's programs run with NONE. OFF: today's texts */
    if (!dpl_fog_key) k.at &= ~FOG_KEYS; else if (!(k.at & FOG_KEYS)) k.at |= FOG_NONE;
    return prog_texts(&k, v, f, NULL);
}
/* COMPILE SHADERS: the GPU layer's seen list (gxm/xgl_seen.h, research/gpu_seen_1122). STRONG: every build links the own
 * GXM layer since R442 (vita/CMakeLists.txt), so a build without the GPU's half fails at link instead of recording nothing */
extern void xgl_seen_add(const void *key32);

static program_t *program_for(uint32_t vs_fnv, uint32_t ps_def, uint32_t bgra, uint32_t swap, uint32_t odd, uint32_t at);
/* gxm96: a keyed program whose pixel half still has to be compiled takes over the fields of today's program for the same draw (the vertex text is the same, so are its
 * constants and their packing) - only when that one needs no compile itself. 1: p can draw.
 * gxm99: a WET_BIT program (gxm/rain.inc) does the same with the draw's dry program, first with its fog key, then without: no hole in the ground or the sky while the first
 * RAIN compiles. The wet vertex text reads the same constant rows; compared here all the same (c_n and the packing map), the record's rows go by p's own */
static int program_stand(program_t *p, const prog_key_t *key)
{
    const program_t *q = NULL;
    const int kill = (p->at & 0xFFu) == ATEST_KILL;                 /* port (12-27): the plain program stands in: a black square round the wheel, never a car without its inside */
    for (unsigned i = kill || p->at & (WET_BIT | CAR_BIT) ? 0u : 1u; i < 2u && !q; ++i) {   /* 0 (gxm99): dry, its fog key kept; 1: dry and today's fog */
        const uint32_t at = p->at & ~(WET_KEYS | CAR_BIT) & (i ? ~FOG_KEYS : ~0u) & (kill ? ~0xFFu : ~0u);
        prog_key_t g = *key; char *v = NULL, *f = NULL; int have = 0;
        g.at = at;
        if (!prog_texts(&g, &v, &f, NULL)) have = xgl_shader_cached(1, v, (unsigned)strlen(v)) && xgl_shader_cached(0, f, (unsigned)strlen(f));
        free(v); free(f);
        if (!have) continue;
        q = program_for(p->vs_fnv, p->ps_va, p->bgra, p->swap, p->odd, at);
        if (q && (q->failed || q->job || q->c_n != p->c_n || (g_vu && memcmp(&g_vu[q - g_progs], &g_vu[p - g_progs], sizeof *g_vu)))) q = NULL;
    }
    if (!q) return 0;
    p->prog = q->prog; p->u_c = q->u_c; p->u_psc = q->u_psc; p->u_fog = q->u_fog; p->u_fogp = q->u_fogp; p->u_atest = q->u_atest; p->u_rect = q->u_rect; p->u_zc = q->u_zc;
    p->vs = q->vs; p->failed = 0; p->stand = 1; g_fk_stand++;
    return 1;
}
static program_t *program_for(uint32_t vs_fnv, uint32_t ps_def, uint32_t bgra, uint32_t swap, uint32_t odd, uint32_t at)
{
    uint32_t dbg = (g_vsdbg ? (2u | g_vsdbg << 8) : g_psdbg) | (uint32_t)g_wclip << 24 | (uint32_t)(g_vstrim_off != 0) << 26   /* a vertex debug view is shown through the colour view; bits 24..: wclip= */
                 | (uint32_t)(dpl_vcolor_clamp != 0) << 27    /* bit 27: the colour outputs clamped (vs_colour_clamp) */
                 | (uint32_t)(dpl_proj_written != 0) << 28    /* bit 28: projective stages only where written (gxm18) */
                 | (uint32_t)vs_remap_on() << 29              /* bit 29: gxm58 B2 VERTEX CONSTANTS PACKED (vs_remap); REV 3: only with the map block */
                 | (uint32_t)(dpl_ps_fastprec != 0 && !(swap & 0xF0u)) << 30;   /* bit 30: gxm92 PIXEL SHADERS FAST (not with a linear stage) */
    g_psf_look[(dbg >> 30) & 1u]++;                       /* gxm92: the counts for the 5 s line */
    if (dpl_ps_fastprec && (swap & 0xF0u)) g_psf_lin++;
    /* a hash index over the table (it was a scan of every program, per draw: ~1,000 draws x a few hundred) */
    enum { PH = 2048 };
    static uint16_t index[PH];                            /* program + 1, 0 = empty */
    uint32_t hk = vs_fnv * 0x9E3779B1u ^ ps_def * 0x85EBCA77u ^ bgra * 0xC2B2AE3Du ^ swap * 0x27D4EB2Fu ^ odd * 0x165667B1u
                ^ at * 0xD3A2646Cu ^ dbg * 0xFD7046C5u;
    unsigned slot = (hk ^ (hk >> 15)) % PH;
    for (unsigned k = 0; k < PH; ++k, slot = (slot + 1) % PH) {
        unsigned i = index[slot];
        if (!i) break;                                    /* not there: made below, at this slot */
        const program_t *q = &g_progs[i - 1];
        if (q->vs_fnv == vs_fnv && q->ps_va == ps_def && q->bgra == bgra && q->swap == swap && q->dbg == dbg && q->odd == odd && q->at == at)
            return q->job ? program_job_done(&g_progs[i - 1]) : q->failed ? NULL : &g_progs[i - 1];
    }
    if (g_nprogs >= MAX_PROGS) { RONCE("program table full\n"); return NULL; }
    index[slot] = (uint16_t)(g_nprogs + 1);
    program_t *p = &g_progs[g_nprogs++];
    memset(p, 0, sizeof *p);
    p->vs_fnv = vs_fnv; p->ps_va = ps_def; p->bgra = bgra; p->swap = swap; p->dbg = dbg; p->odd = odd; p->at = at; p->failed = 1;
    const dpl_vs_source *vs = vs_source(vs_fnv);
    const dpl_ps_source *ps = ps_source(ps_def);
    if (!vs) { RLOG("no translation of vertex program fnv %08X\n", vs_fnv); return NULL; }
    if (!ps) { RLOG("no translation of pixel shader %08X\n", ps_def); return NULL; }
    uint64_t t0 = sceKernelGetProcessTimeWide();
    prog_build_t b = { p, vs, ps, NULL, NULL };
    /* COMPILE SHADERS (GPU CATCHES 1, the Port's choice): this write stays, OUTSIDE prog_texts - not for the texts (wclip
     * comes from the key) but for bd_test (BOUNDS DROP), which reads it until gxm51 rev 3's per-program g_bd_wc; then it may go */
    g_wclip_build = (int)((dbg >> 24) & 3u);
    prog_key_t key;                              /* COMPILE SHADERS: the key; the pixel shader as resolved (ps), not ps_def */
    memset(&key, 0, sizeof key);
    key.vs_fnv = vs_fnv; key.ps_hash = ps->hash; key.ps_va = ps->va; key.bgra = bgra; key.swap = swap; key.dbg = dbg;
    key.odd = odd; key.at = at;
    prog_text_info_t ti;
    if (prog_texts(&key, &b.vtext, &b.ftext, &ti) < 0) {   /* (vs and ps resolved above: not reached) */
        RLOG("[fail] program %u: vs %08X + ps %08X: prog_texts found no source\n", g_nprogs, vs->va, ps->va);
        return NULL;
    }
    if (!(dbg & 0xFFFFFFu)) {                    /* not debug views (dbg bits 0..23); bits 24..29 stay */
        prog_key_t sk = key;                     /* gxm92: bit 30 cleared - prog_texts_cb sets it from the switch, so one record a key */
        sk.dbg &= ~(1u << 30);
        xgl_seen_add(&sk);
    }
    p->c_rd = ti.c_rd;
    p->c_n = ti.c_n;
    if (ti.u_m) {                                /* gxm58 B2 REV 3: the program's own map, in the block (bit 29 came from vs_remap_on) */
        if (!g_vu) {                             /* (not reached: bit 29 needs the block) */
            RLOG("[fail] VERTEX CONSTANTS PACKED (gxm58 REV 3): program %u is packed but there is no map block: not drawn\n", g_nprogs - 1);
            free(b.vtext); free(b.ftext);
            return NULL;
        }
        vu_map_t *v = &g_vu[p - g_progs];
        v->m = (uint8_t)ti.u_m; memcpy(v->map, ti.u_map, (size_t)ti.u_m);
    }
    if ((dbg >> 29) & 1u) { if (ti.u_m) { g_vr_progs++; g_vr_rows_in += (unsigned)ti.c_n; g_vr_rows_out += (unsigned)ti.u_m; } else g_vr_kept++; }
    {   /* gxm18: which PROJECT2D stages read xy / w (all with dpl_proj_written 0, as r336) */
        const uint32_t wm = ti.wmask, pmode = ti.pmode;
        g_pw_progs++;
        for (unsigned t = 0; t < 4; ++t) if ((pmode >> t) & 1u) g_pw_proj[t]++;
        if (pmode & 0xF0u) g_pw_plain++;
        if ((pmode & 0xFu) && g_pw_proj[0] + g_pw_proj[1] + g_pw_proj[2] + g_pw_proj[3] <= 24)
            RLOG("program %u: vs %08X + ps %08X: stage(s)%s%s%s%s read projective (xy / w; the vs writes w of oT mask %X)%s\n",
                 g_nprogs - 1, vs->va, ps_def, (pmode & 1u) ? " t0" : "", (pmode & 2u) ? " t1" : "", (pmode & 4u) ? " t2" : "",
                 (pmode & 8u) ? " t3" : "", wm, ((dbg >> 28) & 1u) ? "" : " - projw=0: every PROJECT2D stage");
    }
    if (dpl_shader_async && xgl_shader_cached && xgl_shader_compile_cache) {
        const int nv = !xgl_shader_cached(1, b.vtext, (unsigned)strlen(b.vtext));
        const int nf = !xgl_shader_cached(0, b.ftext, (unsigned)strlen(b.ftext));
        sjob_t *j = nv || nf ? (sjob_t *)calloc(1, sizeof *j) : NULL;
        if (j) {
            j->vtext = b.vtext; j->ftext = b.ftext; j->vs = vs; j->ps = ps; j->need_v = (uint8_t)nv; j->need_f = (uint8_t)nf; j->t0 = t0;
            const unsigned me = (unsigned)(p - g_progs) + 1u;
            const int stand = ((at & (WET_BIT | CAR_BIT)) || (((at & FOG_KEYS) || (at & 0xFFu) == ATEST_KILL) && !nv)) && program_stand(p, &key);   /* gxm96, gxm99 */
            const int queued = sjob_queue(j);
            if (stand && !queued) j->state = 3;  /* gxm96: the ring is full: asked again at a later lookup, never a stop of the frame */
            if (queued || stand) {
                p->job = j;                      /* its draws are skipped until program_job_done builds it, or drawn by today's program (gxm96) */
                RLOG("program %u: vs %08X + ps %08X not in the shader pack or cache (%s%s%s): compiled in the background, its draws %s until then\n",
                     me, vs->va, ps->va, nv ? "vertex" : "", nv && nf ? " + " : "", nf ? "fragment" : "", stand ? at & CAR_BIT ? "use the game's program" : at & WET_BIT ? "use the dry program" : (at & 0xFFu) == ATEST_KILL ? "use the program without the alpha kill" : "use the program without the fog key" : "skipped");
                return stand ? p : NULL;
            }
            free(j);
        }
    }
    program_finish(p, &b, t0, "");
    free(b.vtext); free(b.ftext);
    return p->failed ? NULL : p;
}

/* program_for's last half: the GL side (render thread), then what setup_rt records carry for the source */
static void program_finish(program_t *p, prog_build_t *b, uint64_t t0, const char *how)
{
    rq_call(program_build, b);                   /* the GL side, where vitaGL lives (render thread) */
    if (p->failed) return;
    if (p->c_rd >= 0 && p->prog < VU_PROGS) {    /* gxm50: rows read by GL program (gxm58 2a: every build; the line profiler-on) */
        const int rd = p->c_rd < p->c_n ? p->c_rd : p->c_n;   /* (a relative program: its window) */
        g_vu_rd[p->prog] = (uint8_t)((rd > 192 ? 192 : rd) + 1);
        if (dpl_gxm_prof)
            RLOG("program %u: vertex constants read %d of the %d uploaded%s (gxm50)\n", (unsigned)(p - g_progs) + 1u, rd,
                 prog_um(p) ? prog_um(p) : p->c_n, prog_um(p) ? " (packed, gxm58)" : "");
    }
    const dpl_vs_source *vs = b->vs;
    const dpl_ps_source *ps = b->ps;
    {   unsigned si = (unsigned)(vs - dpl_vs_sources);   /* what setup_rt records carry for this source */
        uint8_t cn1 = (uint8_t)((p->c_n > 192 ? 192 : p->c_n < 0 ? 0 : p->c_n) + 1);   /* c_n + 1: 0 = not known yet */
        if (si < sizeof g_src_cn && cn1 > g_src_cn[si]) g_src_cn[si] = cn1; }
    const uint32_t at = p->at & 0xFFu;
    RLOG("program %u: vs %08X (fnv %08X, bgra %04X, %d constants) + ps %08X (swap %X, alpha test %s%s%s), %u ms%s\n", (unsigned)(p - g_progs) + 1u, vs->va, p->vs_fnv, p->bgra, p->c_n, ps->va,
         p->swap, at == ATEST_GENERIC ? "at run time" : at == 0 ? "off" : at == ATEST_KILL ? "off, alpha kill" : (const char *const[]){ "never", "<", "=", "<=", ">", "!=", ">=", "always" }[(at - 1) & 7],
         p->dbg ? ", debug output" : "", (p->at & 0x100u) ? ", depth clip" : "", (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000), how);
}

/* program_for's GL half: compile, link, and look up the uniforms - on vitaGL's thread (rq_call). */
static void program_build(void *arg)
{
    prog_build_t *b = (prog_build_t *)arg;
    program_t *p = b->p;
    const dpl_vs_source *vs = b->vs;
    const dpl_ps_source *ps = b->ps;
    char what[64];
    snprintf(what, sizeof what, "vs %08X (bgra %04X)", vs->va, p->bgra);
    GLuint v = compile(GL_CG_VERTEX_SHADER_EXT, b->vtext, what);
    snprintf(what, sizeof what, "ps %08X (swap %X)", ps->va, p->swap);
    GLuint f = compile(GL_CG_FRAGMENT_SHADER_EXT, b->ftext, what);
    if (!v || !f) return;
    p->prog = glCreateProgram();
    if (p->prog && p->prog < sizeof g_bd_wc) g_bd_wc[p->prog] = (uint8_t)((p->dbg >> 24) & 3u);   /* gxm51 rev 3 */
    if (p->prog && p->prog < sizeof g_prog_wet) g_prog_wet[p->prog] = (p->at & (WET_BIT | CAR_BIT)) != 0u;   /* gxm99 */
    glAttachShader(p->prog, v);
    glAttachShader(p->prog, f);
    for (int r = 0; r < 16; ++r)
        if (vs->inputs & (1u << r)) { char nm[8]; snprintf(nm, sizeof nm, "xin%d", r); glBindAttribLocation(p->prog, (GLuint)r, nm); }
    glLinkProgram(p->prog);
    GLint ok = 0;
    glGetProgramiv(p->prog, GL_LINK_STATUS, &ok);
    if (!ok) { RLOG("link failed: vs %08X + ps %08X\n", vs->va, ps->va); return; }
    glUseProgram(p->prog);
    p->u_c = glGetUniformLocation(p->prog, "c");
    {   /* what the compiler kept of the constant array (192 declared; fewer means it was cut and our upload lands wrong) */
        GLint n = 0, size = 0; GLenum type = 0; char nm[32];
        glGetProgramiv(p->prog, GL_ACTIVE_UNIFORMS, &n);
        for (GLint i = 0; i < n; ++i) {
            GLsizei len = 0; nm[0] = 0;
            glGetActiveUniform(p->prog, (GLuint)i, sizeof nm, &len, &size, &type, nm);
            if (!strcmp(nm, "c") || !strncmp(nm, "c[", 2)) { static unsigned k; if (k++ < 60) RLOG("  vs %08X: uniform %s size %d\n", vs->va, nm, (int)size); }
        }
    }
    p->u_psc = glGetUniformLocation(p->prog, "psc");
    p->u_fog = glGetUniformLocation(p->prog, "xv_fogcolor");
    p->u_fogp = glGetUniformLocation(p->prog, "xv_fogp");
    p->u_atest = glGetUniformLocation(p->prog, "xv_atest");
    p->u_rect = glGetUniformLocation(p->prog, "xv_rect");
    p->u_zc = glGetUniformLocation(p->prog, "xv_zc");
    for (int t = 0; t < 4; ++t) {
        char nm[8]; snprintf(nm, sizeof nm, "tex%d", t);
        GLint l = glGetUniformLocation(p->prog, nm);
        if (l >= 0) glUniform1i(l, t);
    }
    p->vs = vs;
    p->failed = 0;
}

/* ---- textures ------------------------------------------------------------------------------------- */

/* One guest texture: its GL name, the GPU-side copy of its texels (`copy`, `bytes` long), the fingerprint
 * of the guest bytes that copy was made from, and the frames it was last checked and used in. */
/* A GXM texture holds the palette and sampler state as well as the texels, and the Xbox sets those per
 * stage: DPL's car body binds one P8 texture to stages 0 and 2 with two palettes (paint and dirt/damage).
 * One shared GL name gave both stages the palette set last - clean cars drawn with the damage palette,
 * rainbow blocks where its indices meant other colours. So each stage gets its own name (sname), set up
 * from the saved `ini` when the texture changed since that stage last used it (gen / sgen). */
typedef struct { uint8_t init, swapped; SceGxmTextureFormat gf; uint32_t w, h, mips, pitch, log_data, log_fmt; void *data; } tex_ini_t;
typedef struct { uint32_t data, format, size; GLuint name; void *copy; int bad, swap, cube; uint32_t hash, bytes, checked, used;
                 GLuint sname[4]; uint32_t gen, sgen[4]; tex_ini_t ini; int cmode; uint32_t chash, gspan;
                 uint8_t amin, amin_done; } tex_t;   /* gxm46: the texels' minimum alpha (tex_min_alpha), once a copy */   /* gspan: the guest bytes hashed (gxm19) */
/* Each copy's fingerprint is taken when it is made and checked with the guest bytes' (every 16 frames): a
 * copy that changed was written by something else in GPU memory - the cars' reflection cube came and went
 * as noise with no new copy made. Logged with its address and copied again; rtrig.txt copycheck=0 off. */
static int g_copycheck = 0;               /* off: it found nothing in 30 min of play, and reads CDRAM (uncached) */
static unsigned g_tex_clobbered, g_tex_repaired;
/* rtrig.txt texpeek=<ps hex>,<stage> / cubemip=N (exec_tex; diagnosis of the road's reflection) */
static uint32_t g_texpeek_ps, g_exec_ps;
static unsigned g_texpeek_stage, g_texpeek_n;
static int g_cubemip;
static GLuint g_cube_fallback;             /* a black cube map: what a cube stage we can't show samples */
/* rtrig.txt cubemode=N (diagnosis: the cars' reflection showed noise, its cube's guest bytes decode fine):
 * 0 the cube as it is made, 1 its faces copied in the Xbox's block order (not reordered), 2 shown as a 2-D
 * texture (its first face, sampled with the coordinate's xy). A cube is copied again when it changes. */
static int g_cubemode;
/* rtrig.txt cubefs=N (r349, diagnosis: the cars' reflection showed other textures where the reflection points
 * along some axes): the bytes from one face's start to the next in the GPU copy; 0 = the default (the face's
 * whole mip chain rounded up to 4 KB, exec_tex). A cube is copied again when it changes. */
static uint32_t g_cubefs;
#define TEX_HASH 4096
static tex_t g_tex[TEX_HASH];
static GLuint g_tex_fallback;              /* 1x1 transparent black: what a stage we can't show samples */
static unsigned g_tex_recopies, g_tex_copied_kb;
#include "gxm/textab.inc"                  /* gxm95: a texture's slot in g_tex; unused copies given back */

/* GPU copies are freed a few frames after they stop being used: the GPU draws a frame or two behind the
 * CPU - and the render thread up to a frame behind the game - so a copy still read must not be handed out
 * again: 5 frames. The city frees thousands of vertex conversions; the queue is sized so that its overflow
 * path (an immediate free) stays unused. */
#define GPU_FREE_RING 16384
#define GPU_FREE_FRAMES 5
static struct { void *p; unsigned frame; } g_free_q[GPU_FREE_RING];
static unsigned g_free_head, g_free_tail;
static void gpu_free_later(void *p)
{
    if (!p) return;
    vgl_lock();                                    /* both threads queue (resolve_inputs' vertex cache) */
    if (g_free_head - g_free_tail >= GPU_FREE_RING) {
        RONCE("GPU free queue full: freeing early\n");
        vglFree(g_free_q[g_free_tail % GPU_FREE_RING].p); g_free_tail++;
    }
    g_free_q[g_free_head % GPU_FREE_RING].p = p;
    g_free_q[g_free_head % GPU_FREE_RING].frame = g_frame;
    g_free_head++;
    vgl_unlock();
}
static void gpu_free_due(void)
{
    vgl_lock();
    if (g_free_tail == g_free_head || g_frame - g_free_q[g_free_tail % GPU_FREE_RING].frame < GPU_FREE_FRAMES) { vgl_unlock(); return; }
    while (g_free_tail != g_free_head && g_frame - g_free_q[g_free_tail % GPU_FREE_RING].frame >= GPU_FREE_FRAMES) {
        vglFree(g_free_q[g_free_tail % GPU_FREE_RING].p);
        g_free_tail++;
    }
    vgl_unlock();
}

/* Content fingerprint of a texture's guest bytes, taken at most once a frame per texture - the prototype's
 * scheme. DPL streams the city's textures into memory it reuses: a header can keep its address, format and
 * size while its texels change, and a copy made at the first bind kept whatever was there then (often
 * nothing yet: black). Up to 8 KB is hashed whole; bigger textures by 512 16-byte samples, one per
 * stride with a jittered offset inside it (a fixed offset can alias with the pitch and see one column). */
extern int dpl_vc_hash_pf;                /* gxm15 (below, with vc_hash): the hashes' prefetch */
/* gxm19 (the kubridge K6 pricing): the guest pages the caches' checks read - 0 vertex full hashes, 1 vertex samples,
 * 2 texture re-checks; at most maxp pages a call (a sampled hash reads one line in each of up to 512 / 16 places).
 * The 5 s line "guest pages behind the caches" (gxm/vcache2.inc cache_pages_report) shows them a frame. */
static uint64_t g_rc_pages[3];
static inline void rc_count(unsigned k, const void *p, uint32_t n, uint32_t maxp)
{
    const uintptr_t a = (uintptr_t)p;
    const uint32_t pg = n ? (uint32_t)(((a + n - 1u) >> 12) - (a >> 12) + 1u) : 0u;
    g_rc_pages[k] += pg < maxp ? pg : maxp;
}
static uint32_t tex_hash(const uint8_t *p, uint32_t n)
{
    uint32_t h = 0x811C9DC5u ^ n, w[4];
    if (n <= 8192) {
        uint32_t i = 0;
        for (; i + 4 <= n; i += 4) { memcpy(w, p + i, 4); h = (h ^ w[0]) * 0x01000193u; }
        for (; i < n; ++i) h = (h ^ p[i]) * 0x01000193u;
        return h;
    }
    uint32_t stride = n / 512, mask = 1;
    while ((mask << 1) <= stride - 16) mask <<= 1;
    mask = (mask - 1) & ~15u;
    for (uint32_t k = 0; k < 512; ++k) {
        if (dpl_vc_hash_pf && k + 8u < 512u) __builtin_prefetch(p + (k + 8u) * stride + ((((k + 8u) * 2654435761u) >> 9) & mask));   /* gxm15 */
        memcpy(w, p + k * stride + (((k * 2654435761u) >> 9) & mask), 16);
        h = (h ^ w[0]) * 0x01000193u; h = (h ^ w[1]) * 0x01000193u;
        h = (h ^ w[2]) * 0x01000193u; h = (h ^ w[3]) * 0x01000193u;
    }
    return h;
}

/* GPU memory for a texture copy (in_vram: gpu_alloc_tex) or a converted vertex stream (main RAM); when the
 * pool is short, the copies of textures unused for a second are given back first. */
static void *gpu_alloc_short(uint32_t bytes, int in_vram)
{
    void *p = in_vram ? gpu_alloc_tex(bytes) : gpu_alloc(bytes);
    if (p) return p;
    unsigned freed = 0;
    for (unsigned i = 0; i < TEX_HASH; ++i) {
        tex_t *t = &g_tex[i];
        if (t->copy && g_tex_frame - t->used > 60) {   /* gxm95: `used` counts rendered frames */
            tt_gone(t);
            gpu_free_later(t->copy); t->copy = NULL; t->data = 0; freed++; }
    }
    RLOG("texture memory short (%u KB wanted): released %u textures unused for 60 frames\n", bytes >> 10, freed);
    return in_vram ? gpu_alloc_tex(bytes) : gpu_alloc(bytes);
}
static void *tex_alloc(uint32_t bytes) { return gpu_alloc_short(bytes, 1); }

static int xbox_to_gxm(uint32_t f, SceGxmTextureFormat *g, int *bpp, int *linear, int *dxt)
{
    *linear = 0; *dxt = 0;
    switch (f) {
    case 0x00: *g = SCE_GXM_TEXTURE_FORMAT_U8_1RRR; *bpp = 8; return 0;            /* L8 */
    case 0x01: *g = SCE_GXM_TEXTURE_FORMAT_U8_RRRR; *bpp = 8; return 0;            /* AL8 */
    case 0x02: *g = SCE_GXM_TEXTURE_FORMAT_U1U5U5U5_ARGB; *bpp = 16; return 0;     /* A1R5G5B5 */
    case 0x03: *g = SCE_GXM_TEXTURE_FORMAT_X1U5U5U5_1RGB; *bpp = 16; return 0;     /* X1R5G5B5 */
    case 0x04: *g = SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_ARGB; *bpp = 16; return 0;     /* A4R4G4B4 */
    case 0x05: *g = SCE_GXM_TEXTURE_FORMAT_U5U6U5_RGB; *bpp = 16; return 0;        /* R5G6B5 */
    case 0x06: *g = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ARGB; *bpp = 32; return 0;     /* A8R8G8B8 */
    case 0x07: *g = SCE_GXM_TEXTURE_FORMAT_X8U8U8U8_1RGB; *bpp = 32; return 0;     /* X8R8G8B8 */
    case 0x0B: *g = g_pal_abgr ? SCE_GXM_TEXTURE_FORMAT_P8_ABGR : SCE_GXM_TEXTURE_FORMAT_P8_ARGB; *bpp = 8; return 0;   /* P8: palette of D3DCOLORs (g_pal_abgr) */
    case 0x0C: *g = SCE_GXM_TEXTURE_FORMAT_UBC1_ABGR; *bpp = 4; *dxt = 8; return 0;   /* DXT1 */
    case 0x0E: *g = SCE_GXM_TEXTURE_FORMAT_UBC2_ABGR; *bpp = 8; *dxt = 16; return 0;  /* DXT3 */
    case 0x0F: *g = SCE_GXM_TEXTURE_FORMAT_UBC3_ABGR; *bpp = 8; *dxt = 16; return 0;  /* DXT5 */
    case 0x10: *g = SCE_GXM_TEXTURE_FORMAT_U1U5U5U5_ARGB; *bpp = 16; *linear = 1; return 0;
    case 0x11: *g = SCE_GXM_TEXTURE_FORMAT_U5U6U5_RGB; *bpp = 16; *linear = 1; return 0;
    case 0x12: *g = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ARGB; *bpp = 32; *linear = 1; return 0;
    case 0x13: *g = SCE_GXM_TEXTURE_FORMAT_U8_1RRR; *bpp = 8; *linear = 1; return 0;
    case 0x19: *g = SCE_GXM_TEXTURE_FORMAT_U8_R000; *bpp = 8; return 0;            /* A8 */
    case 0x1A: *g = SCE_GXM_TEXTURE_FORMAT_U8U8_GRRR; *bpp = 16; return 0;         /* A8L8 */
    case 0x1C: *g = SCE_GXM_TEXTURE_FORMAT_X1U5U5U5_1RGB; *bpp = 16; *linear = 1; return 0;
    case 0x1D: *g = SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_ARGB; *bpp = 16; *linear = 1; return 0;
    case 0x1E: *g = SCE_GXM_TEXTURE_FORMAT_X8U8U8U8_1RGB; *bpp = 32; *linear = 1; return 0;
    case 0x1F: *g = SCE_GXM_TEXTURE_FORMAT_U8_R000; *bpp = 8; *linear = 1; return 0;
    case 0x20: *g = SCE_GXM_TEXTURE_FORMAT_U8U8_GRRR; *bpp = 16; *linear = 1; return 0;
    case 0x24: *g = SCE_GXM_TEXTURE_FORMAT_YUYV422_CSC0; *bpp = 16; *linear = 1; return 0;   /* YUY2 (movies) */
    case 0x25: *g = SCE_GXM_TEXTURE_FORMAT_UYVY422_CSC0; *bpp = 16; *linear = 1; return 0;   /* UYVY */
    default: return -1;
    }
}

/* DXT: the Xbox stores 4x4 blocks in rows per level; GXM wants each level's blocks twiddled. Xita's
 * xv_bc_reorder_range does it per level (power-of-two block counts, which Xbox swizzled textures always
 * have); the level sizes are Xita's xv_bc_level_bytes. */
static void *dxt_copy(const uint8_t *src, uint32_t w, uint32_t h, uint32_t levels, int block, uint32_t *bytes)
{
    uint32_t total = xv_bc_chain_bytes(w, h, levels, (unsigned)block);
    uint8_t *dst = (uint8_t *)tex_alloc(total);
    if (!dst) return NULL;
    uint32_t off = 0;
    for (uint32_t l = 0, lw = w, lh = h; l < levels; ++l, lw = lw > 1 ? lw >> 1 : 1, lh = lh > 1 ? lh >> 1 : 1) {
        uint32_t bw = (lw + 3) / 4, bh = (lh + 3) / 4;
        if (xv_bc_reorder_range(dst + off, src + off, lw, lh, (unsigned)block, 0, bw * bh) < 0)
            memcpy(dst + off, src + off, (size_t)bw * bh * (uint32_t)block);
        off += xv_bc_level_bytes(lw, lh, (unsigned)block);
    }
    *bytes = total;
    return dst;
}

static SceGxmTextureAddrMode gxm_wrap(uint32_t a)    /* D3DTADDRESS_* */
{
    switch (a) {
    case 2: return SCE_GXM_TEXTURE_ADDR_MIRROR;                  /* MIRROR */
    case 3: case 4: case 5: return SCE_GXM_TEXTURE_ADDR_CLAMP;   /* CLAMP, BORDER, CLAMPTOEDGE */
    default: return SCE_GXM_TEXTURE_ADDR_REPEAT;                 /* WRAP */
    }
}

/* P8: the stage's palette (SetPalette; 256 >> n D3DCOLOR entries in guest RAM). GXM wants the palette 64-byte
 * aligned; one that isn't is copied (a few, kept by address, refreshed every bind - 1 KB). */
/* The palette a P8 stage's texture is to use (exec_tex sets it), or NULL */
static void *palette_for(unsigned stage)
{
    uint32_t pal = xd3d_state.palette[stage];
    if (!pal) { RONCE("P8 texture without a palette\n"); return NULL; }
    void *host = guest_span(pal, 1024);
    if (!host) return NULL;
    {   /* each distinct palette once: its first entries and how its alphas are spread (the cars' paint mask) */
        static uint32_t seen[16]; static unsigned ns; unsigned i;
        for (i = 0; i < ns; ++i) if (seen[i] == pal) break;
        if (i == ns && ns < 16) {
            seen[ns++] = pal;
            const uint32_t *e = (const uint32_t *)host; unsigned a0 = 0, amid = 0, a255 = 0;
            for (unsigned k = 0; k < 256; ++k) { unsigned a = e[k] >> 24; if (a == 0) a0++; else if (a == 255) a255++; else amid++; }
            RLOG("palette %08X (stage %u): %08X %08X %08X %08X %08X %08X %08X %08X; alpha: %u zero, %u partial, %u full\n", pal, stage,
                 e[0], e[1], e[2], e[3], e[64], e[128], e[192], e[255], a0, amid, a255);
        }
    }
    /* Every palette is copied, aligned or not. The GPU reads it a frame or more after this (the render
     * thread, then the GPU), and guest RAM is CPU-cached and not coherent with it: an aligned palette read
     * in place showed as rainbow noise on the cars once the render thread went in (the game rewrites palettes
     * in place). Copies go round a ring and are never written again while in use; one whose bytes are
     * unchanged since it was made is used again (a few hundred P8 binds a frame, a few dozen palettes). */
    enum { RING = 2048, MEMO = 128 };
    static uint8_t *ring;
    static unsigned next;
    static struct { uint32_t pal, hash, seq; } memo[MEMO];
    /* gxm/recside.inc (dpl_rec_fast): each memo entry's bytes also in cached memory (the ring is GPU memory, not
     * cached), compared with NEON instead of hashing the palette every bind; shadow_pal[m] = the palette they are */
    static uint8_t *shadow;
    static uint32_t shadow_pal[MEMO];
    if (!ring && !(ring = (uint8_t *)gpu_alloc(RING * 1024))) return NULL;
    unsigned m = (pal >> 6) % MEMO;
    if (dpl_rec_fast && (shadow || (shadow = (uint8_t *)malloc(MEMO * 1024)) != NULL)) {
        uint8_t *sh = shadow + (size_t)m * 1024;
        if (memo[m].pal == pal && shadow_pal[m] == pal && next - memo[m].seq < RING - 64 && same_1k(sh, (const uint8_t *)host))
            return ring + (size_t)(memo[m].seq % RING) * 1024;
        uint8_t *copy = ring + (size_t)(next % RING) * 1024;
        memcpy(copy, host, 1024);
        memcpy(sh, host, 1024);
        shadow_pal[m] = pal;
        memo[m].pal = pal; memo[m].hash = 0; memo[m].seq = next++;
        return copy;
    }
    uint32_t h = tex_hash((const uint8_t *)host, 1024);
    if (memo[m].pal == pal && memo[m].hash == h && next - memo[m].seq < RING - 64)
        return ring + (size_t)(memo[m].seq % RING) * 1024;
    uint8_t *copy = ring + (size_t)(next % RING) * 1024;
    memcpy(copy, host, 1024);
    memo[m].pal = pal; memo[m].hash = h; memo[m].seq = next++;
    shadow_pal[m] = 0;                        /* the shadow (if any) no longer this entry's bytes */
    return copy;
}

/* Textures the CPU rewrites every frame (the movies): written straight into an uncached buffer that the
 * texture then points at, so the GPU never reads stale cache lines of guest RAM. */
/* Three buffers in turn: a new frame goes to the next one and the texture is re-pointed to it at the next
 * bind. Rewritten in place, the picture never changed on screen (the first contents stayed: the GPU's
 * texture cache is keyed by address - vitaGL and the THUG port, which re-upload, get a new allocation every
 * frame), and the CPU would also overwrite a frame the GPU is still drawing. */
static volatile uint32_t g_tex_repoint;    /* dpl_render_movie_planes: cached copies of this texture to drop */
#define MOVIE_BUFS 3
static struct { uint32_t data, w, h; uint8_t *buf[MOVIE_BUFS]; int cur; } g_shadow[8];
static unsigned g_shadow_short;            /* gxm73: pictures since the memory for a movie's buffers ran short (the player's thread only) */
#define SHADOW_CD_FLOOR (16u << 20)        /* gxm73: video memory left free after a movie's buffers (textures, targets): as RPO_FLOOR, VC2_CD_FLOOR */
/* The movie texture (the game's 512x512 YUY2 surface the Bink player copies each frame into) is shown from
 * a planar YUV 4:2:0 buffer instead, GXM's YUV420P3 with the BT.601 conversion in the texture unit - the
 * format vitaGL and the THUG Vita port drive (GXM's packed YUYV422 sampled as constant green here). The
 * layout is vitaGL's: Y w x h, then U and V (w/2 x h/2 each). */
static void *shadow_of(uint32_t data, uint32_t *w, uint32_t *h)
{
    for (int i = 0; i < 8; ++i)
        if (g_shadow[i].buf[0] && g_shadow[i].data == data) { *w = g_shadow[i].w; *h = g_shadow[i].h; return g_shadow[i].buf[g_shadow[i].cur]; }
    return NULL;
}
/* gxm72: the buffer after the current one: the one longest not written (black until the third picture) */
static void *shadow_idle(uint32_t data)
{
    for (int i = 0; i < 8; ++i) if (g_shadow[i].buf[0] && g_shadow[i].data == data) return g_shadow[i].buf[(g_shadow[i].cur + 1) % MOVIE_BUFS];
    return NULL;
}
uint8_t *dpl_render_movie_planes(uint32_t guest, uint32_t w, uint32_t h, uint8_t **u, uint8_t **v)
{
    if (!g_on || guest < 0x80000000u) return NULL;
    uint32_t data = guest & 0x7FFFFFFFu, ysz = w * h, csz = (w / 2) * (h / 2);
    for (int i = 0; i < 8; ++i)
        if (g_shadow[i].buf[0] && g_shadow[i].data == data && g_shadow[i].w == w && g_shadow[i].h == h) {
            int next = (g_shadow[i].cur + 1) % MOVIE_BUFS;
            g_shadow[i].cur = next;                     /* the caller fills it now; the draws recorded from then on show it */
            *u = g_shadow[i].buf[next] + ysz; *v = *u + csz;
            return g_shadow[i].buf[next];
        }
    for (int i = 0; i < 8; ++i)
        if (!g_shadow[i].buf[0]) {
            /* gxm73: all three, or none and no slot: RAM first, else all of them from video memory (never mixed), which keeps
             * SHADOW_CD_FLOOR free. Without them the movie is green: the GPU cannot sample its YUY2 texture (shadow_of, above). Nobody has seen a buffer before the slot is written, so what was taken goes back at once. */
            const uint32_t sz = ysz + 2 * csz;
            uint8_t *b[MOVIE_BUFS];
            int got = 0, had[2] = { 0, 0 }, cd = 0;
            for (; cd < 2; ++cd) {
                if (cd && vglMemFree(VGL_MEM_VRAM) < (size_t)sz * MOVIE_BUFS + SHADOW_CD_FLOOR) { had[1] = -1; break; }
                while (got < MOVIE_BUFS && (b[got] = (uint8_t *)vgl_alloc_locked(sz, cd ? VGL_MEM_VRAM : VGL_MEM_RAM))) ++got;
                if (got == MOVIE_BUFS) break;
                had[cd] = got;
                while (got > 0) { vgl_lock(); vglFree(b[--got]); vgl_unlock(); }
            }
            if (got < MOVIE_BUFS) {
                if (!g_shadow_short++)                  /* one line a shortage; every later picture tries again */
                    RLOG("[fail] movie %08X: no memory for %d picture buffers of %u KB: RAM had room for %d (free %u KB), video memory %s (free %u KB, %u KB stay free): "
                         "the movie is green (its sound goes on) until there is more\n", data, MOVIE_BUFS, (unsigned)(sz >> 10), had[0], (unsigned)(vglMemFree(VGL_MEM_RAM) >> 10),
                         had[1] < 0 ? "is at its floor" : "could not give them", (unsigned)(vglMemFree(VGL_MEM_VRAM) >> 10), SHADOW_CD_FLOOR >> 10);
                return NULL;
            }
            if (g_shadow_short) { RLOG("movie %08X: picture buffers made after %u pictures without\n", data, g_shadow_short); g_shadow_short = 0; }
            for (int k = 0; k < MOVIE_BUFS; ++k) {
                memset(b[k], 16, ysz); memset(b[k] + ysz, 128, 2 * csz);      /* black */
                g_shadow[i].buf[k] = b[k];
            }
            g_shadow[i].w = w; g_shadow[i].h = h; g_shadow[i].cur = 0;
            __atomic_store_n(&g_shadow[i].data, data, __ATOMIC_RELEASE);      /* last: from here on the other threads find it */
            __atomic_store_n(&g_tex_repoint, data, __ATOMIC_RELEASE);   /* re-point it (bind_texture, render thread) */
            RLOG("texture %08X: %u x %ux%u planar YUV 4:2:0 buffers for the movie frames, in %s\n", data, MOVIE_BUFS, w, h,
                 cd ? "video memory (RAM was full)" : "RAM");
            *u = g_shadow[i].buf[0] + ysz; *v = *u + csz;
            return g_shadow[i].buf[0];
        }
    RONCE("[fail] movie %08X: all 8 movie surfaces are in use: this movie is green (its sound goes on)\n", data);
    return NULL;
}

/* gxm31 SPEED BLUR + GLOW: REAL. The game's glow / speed-blur chain draws into offscreen colour targets (swizzled
 * A8R8G8B8 surfaces, 128x128 and 256x256), samples them and the back buffer, and blends the result over the frame:
 *   A (mid-frame): the back buffer's alpha -> 128 target, 4-tap blurs between the two 128 targets, added into the
 *     back buffer's alpha (the glow mask);
 *   B (the frame's end): back buffer -> 256 (4 taps, c0..c3 0.25), a 256 blur, the SPEED BLUR composite (vs 0031A318 /
 *     ps 00313A10: rgb = the blur, alpha = the vignette mask's alpha x c1.a, over the frame); back buffer -> 128,
 *     blurs, the BLOOM add (vs 00319E78, additive).
 * Without this the targets are never drawn (DSKIP "offscreen") and UNDRAWN TARGET DRAWS skips what reads them. With
 * dpl_glow_real (exported, = 0, menu SPEED BLUR + GLOW, rtrig glowreal=) 1 SPEED BLUR (the 256 targets only: chain B's
 * blur and composite) or 2 ALL, a draw or clear into such a target goes to a target of ours (glr_enter: exec_target
 * binds its framebuffer on the render thread), a texture on its surface samples it, and the back buffer read by a draw
 * into one samples the game frame's own texture (g_fbo_tex: its scene ends there, which the GPU finishes first). The
 * game frame's depth-stencil is then kept across its scenes (xgl_fbo_force_ds: stored and loaded, ~1.5 MB each way a
 * split). Only with the game frame (DPL_FBO) drawn proportionally into the whole target (no side bars, crop or render
 * scale); otherwise the draws are skipped as before (and noted as undrawn). Entries are kept by surface (the handles
 * 003E00F4 / 003E010C are re-pointed between the 256 and 128 surfaces), at most GLR_MAX, never removed. */
int dpl_glow_real = 0;
#define GLR_MAX 4u
#define GLR_BB 0xFFu                          /* a stage's substitution: the game frame (the back buffer) */
static struct { uint32_t lo, hi; int w, h; unsigned drawn; } g_glr[GLR_MAX];   /* the game thread's: surface, size, last frame drawn into */
static unsigned g_glr_n;                      /* entries made */
static unsigned g_glr_rec;                    /* the game thread's: where the records go (0 the game frame, else 1 + entry) */
static float g_glr_sv_sx, g_glr_sv_sy;        /* the game frame's mapping while the records go to a target */
static int g_glr_sv_ox, g_glr_sv_oy, g_glr_sv_vw, g_glr_sv_vh;
static unsigned g_glr_draws, g_glr_splits, g_glr_refused;   /* since the 5 s line: draws / clears into targets, game-frame splits, refused */
extern int dpl_own_glow, dpl_own_blur;        /* gxm108 (gxm/ownfx.inc) */
static int g_own_st; static void own_emit(void);
static int g_own_done, g_own_last;            /* the render thread's: this frame is on the display already, its HUD goes there; the last shown one was */
static uint32_t glr_bb_data(void);            /* the back buffer's surface (below the hooks' g_rt_back) */
extern void xgl_fbo_force_ds(unsigned fb, int on) __attribute__((weak));   /* gxm31 gxm/xgl_core.c */
/* the entry (1 + index) whose surface holds `data` with this size (w < 0: any size), drawn this frame or the last
 * when `live`; 0 none */
static unsigned glr_find(uint32_t data, int w, int h, int live)
{
    const uint32_t d = data & 0x03FFFFFFu;
    for (unsigned i = 0; i < g_glr_n; ++i)
        if (d >= g_glr[i].lo && d < g_glr[i].hi && (w < 0 || (g_glr[i].w == w && g_glr[i].h == h)) && (!live || g_frame - g_glr[i].drawn < 2u))
            return i + 1u;
    return 0;
}
/* a texture header's substitution: 1 + entry (a target of ours), GLR_BB (the back buffer, read by a draw into a target),
 * 0 none */
static unsigned glr_stage_of(uint32_t h)
{
    if (!dpl_glow_real || !h || !g_glr_n) return 0;
    const uint32_t d = X_M32(h + 4), f = X_M32(h + 12);
    if (g_glr_rec && (d & 0x03FFFFFFu) == glr_bb_data()) return GLR_BB;
    if (X_M32(h + 16)) return 0;              /* linear: not one of ours (ours are swizzled surfaces) */
    return glr_find(d, 1 << X_FMT_USIZE(f), 1 << X_FMT_VSIZE(f), 1);
}
static unsigned glr_stage(unsigned stage) { return glr_stage_of(xd3d_state.texture[stage]); }
static int glr_bind(unsigned stage, rtex_t *o, const rtex_t *rq);   /* bind_texture's (below the hooks) */
/* gxm106 (GPU backend, 12-24, ADD96 BA438): the size word a read of the game frame is scaled by. The game draws into the top left part of its back buffer (D3DDevice_SetBackBufferScale, 1.0 x 0.7 in play:
 * 672 of the Xbox's 960 rows) and its blur and glow read just that part. Our frame always fills its target, so the part is the whole texture: 1 / (480 x 0.7) and not 1 / 480. Before this the chain took
 * the top 70 % of the picture, stretched over the screen: R444's "smear" that was left after VIEWPORT RESET ON TARGET SWITCH. Checked against the Xbox's own targets: research/gpu_glowmap_1224r2 */
static uint32_t glr_bb_size(uint32_t size)
{
    const float sx = xd3d_state.bb_scale_x, sy = xd3d_state.bb_scale_y;
    if (!(sx > 0.0f && sx <= 1.0f && sy > 0.0f && sy <= 1.0f)) return size;   /* never set yet */
    const uint32_t w = (uint32_t)((float)((size & 0xFFFu) + 1u) * sx + 0.5f), h = (uint32_t)((float)(((size >> 12) & 0xFFFu) + 1u) * sy + 0.5f);
    return w && h ? (size & 0xFF000000u) | (w - 1u) | (h - 1u) << 12 : size;
}

/* 1 when the stage's texture is linear (sampled with texel coordinates on the NV2A) */
static uint32_t stage_linear(unsigned stage)
{
    uint32_t h = xd3d_state.texture[stage];
    if (!h) return 0;
    SceGxmTextureFormat gf; int bpp, linear, dxt;
    if (xbox_to_gxm(X_FMT_FORMAT(X_M32(h + 12)), &gf, &bpp, &linear, &dxt) < 0) return 0;
    return linear != 0;
}

/* 1 when the stage's texture is a swizzled one bound transposed (its coordinates get swapped) */
static uint32_t stage_swap(unsigned stage)
{
    uint32_t h = xd3d_state.texture[stage];
    if (!h) return 0;
    if (dpl_glow_real && g_glr_n && glr_stage(stage)) return 0;   /* gxm31: one of our targets (linear, not transposed) or the game frame */
    SceGxmTextureFormat gf; int bpp, linear, dxt;
    uint32_t format = X_M32(h + 12);
    if (xbox_to_gxm(X_FMT_FORMAT(format), &gf, &bpp, &linear, &dxt) < 0) return 0;
    return !linear && !dxt;
}

/* Bytes of guest memory a texture's texels occupy, every level: what is copied and fingerprinted. */
/* An Xbox cube map: six faces in +X -X +Y -Y +Z -Z order, each a whole mip chain, each face rounded up
 * to 128 bytes (D3DTEXTURE_CUBEMAP_FACE_ALIGNMENT) */
static uint32_t cube_face_stride(uint32_t w, uint32_t h, uint32_t mips, int dxt, int bpp)
{
    uint32_t n = dxt ? xv_bc_chain_bytes(w, h, mips, (unsigned)dxt) : 0;
    if (!dxt) for (uint32_t l = 0; l < mips; ++l, w = w > 1 ? w >> 1 : 1, h = h > 1 ? h >> 1 : 1) n += (w * h * (uint32_t)bpp + 7) / 8;
    return (n + 127u) & ~127u;
}
static uint32_t tex_span(uint32_t format, uint32_t size, int bpp, int linear, int dxt)
{
    if (linear) return (((size >> 24) & 0xFF) + 1) * 64 * (((size >> 12) & 0xFFF) + 1);
    uint32_t w = 1u << X_FMT_USIZE(format), h = 1u << X_FMT_VSIZE(format), mips = X_FMT_MIPS(format) ? X_FMT_MIPS(format) : 1;
    if (format & X_FMT_CUBEMAP) return cube_face_stride(w, h, mips, dxt, bpp) * 6u;
    if (dxt) return xv_bc_chain_bytes(w, h, mips, (unsigned)dxt);
    uint32_t n = 0;
    for (uint32_t l = 0; l < mips; ++l, w = w > 1 ? w >> 1 : 1, h = h > 1 ? h >> 1 : 1) n += (w * h * (uint32_t)bpp + 7) / 8;
    return n;
}

/* rtrig.txt cubedump=1: the next four distinct cube maps bound, their guest bytes as they are, into
 * ux0:data/DPLVita/cube_<data>.bin behind a header of eight words (data, format, size, bytes, stage, header,
 * pixel shader def, vertex program), followed by the def's 0xF0 bytes - the cars' reflection showed noise;
 * decoded on the PC (diagnosis). */
static int g_cubedump;
static void cube_dump(unsigned stage, uint32_t h, uint32_t data, uint32_t format, uint32_t size, const uint8_t *src, uint32_t span)
{
    static uint32_t done[4]; static unsigned ndone;
    if (g_cubedump == 4) ndone = 0;           /* a new request */
    for (unsigned i = 0; i < ndone; ++i) if (done[i] == data) return;
    if (ndone < 4) done[ndone++] = data;
    g_cubedump--;
    char path[64];
    snprintf(path, sizeof path, "ux0:data/DPLVita/cube_%08X.bin", data);
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) { RLOG("cubedump: can't write %s (0x%08X)\n", path, (unsigned)fd); return; }
    uint32_t hd[8] = { data, format, size, span, stage, h, xd3d_state.ps_def, xd3d_state.vs_program };
    sceIoWrite(fd, hd, sizeof hd);
    sceIoWrite(fd, src, span);
    if (xd3d_state.ps_def) sceIoWrite(fd, X_G(xd3d_state.ps_def), 0xF0);   /* then the def as drawn (texture modes) */
    sceIoClose(fd);
    RLOG("cubedump: %s (stage %u, header %08X, format %08X, %u bytes, ps %08X)\n", path, stage, h, format, span, xd3d_state.ps_def);
}

/* A stage we can't show samples transparent black, not whatever the unit held before (exec_tex). */
extern int dpl_reflections_off;            /* decomp dpl_material_param_hle.c: the CAR REFLECTIONS switch (1 = off) */
static int bind_fallback(unsigned stage, rtex_t *o)
{
    (void)stage;
    o->kind = 0;
    return 0;
}

/* 1 when the stage's texture is a cube map we sample as one (DXT, as DPL's reflection maps are): the
 * fragment program then declares a samplerCUBE and reads it with the whole 3-D coordinate. The NV2A does
 * the same when a cube texture sits in a PROJECT2D stage (DPL's vertex programs write a reflection vector
 * to that stage's coordinate); read as one 2-D face, the cars took on whatever patch of the environment
 * the vector happened to land on - a cyan sky over the paint, changing with the camera. */
static uint32_t stage_cube(unsigned stage)
{
    uint32_t h = xd3d_state.texture[stage];
    if (!h) return 0;
    uint32_t format = X_M32(h + 12);
    SceGxmTextureFormat gf; int bpp, linear, dxt;
    if (!(format & X_FMT_CUBEMAP) || xbox_to_gxm(X_FMT_FORMAT(format), &gf, &bpp, &linear, &dxt) < 0) return 0;
    return dxt != 0 && g_cubemode != 2;
}

/* Record the stage's texture for exec_tex; 0 when there is none we can show (the fallback is recorded).
 *
 * Every texture is drawn from a copy in GPU memory (Xita's texture path decodes into GPU memory too):
 * guest RAM is CPU-cached, and the GPU does not see what is still in the caches. The copy is checked
 * against the guest bytes once a frame (tex_hash) and made again when they changed. All of that happens
 * here, on the game's thread; the GXM texture (vitaGL's, by name) is set up from the record by exec_tex. */
/* The game's thread: what bind_texture needs of this moment, captured - the header's words, the stage's
 * sampler states and (P8) the palette, copied now because the game rewrites palettes in place. The texture
 * cache, the copies and the fingerprints are then the render thread's (bind_texture from exec_draw), unless
 * g_defer_tex is off (DPL_DEFER_TEX=0 / rtrig.txt defertex=0): then bind_texture runs here at once. */
/* port (12-24): VITA BUTTON ICONS (dpl/dpl_vitaicons.c): the font's icon page and the save pictures are shown from texels of ours. The request's header word becomes ours and rq says which
 * (1 + dpl_vi_request's answer: 2 the page, 3..6 a save picture); bind_texture takes the texels. Every compare of a stage has rq and rq_format, and a draw is joined only by the game's own
 * header words, so a swapped stage never joins one that is not */
unsigned dpl_vi_request(uint32_t data, uint32_t *format, const uint32_t **pal);
const void *dpl_vi_px(unsigned what, uint32_t data);
static __attribute__((noinline)) void vi_stage(rtex_t *o)
{
    static uint32_t *copy;                             /* the page's colours in GPU memory, written once */
    const uint32_t *pal; uint32_t f = o->rq_format;
    const unsigned w = dpl_vi_request(o->rq_data, &f, &pal);
    if (!w) return;
    if (pal) {
        if (!copy) { uint32_t *p = (uint32_t *)gpu_alloc(1024); if (!p) return; memcpy(p, pal, 1024); copy = p; }
        o->rq_pal = copy;
    }
    o->rq_format = f; o->rq = (uint8_t)(1u + w);
}
static void tex_request(unsigned stage, rtex_t *o)
{
    memset(o, 0, sizeof *o);
    uint32_t h = xd3d_state.texture[stage];
    if (!h) return;                                    /* kind 0: the fallback */
    o->rq = 1; o->rq_h = h;
    const uint8_t *hh = dpl_rec_fast ? (const uint8_t *)guest_span(h, 20) : NULL;   /* gxm/recside.inc: one lookup */
    if (hh) { memcpy(&o->rq_data, hh + 4, 4); memcpy(&o->rq_format, hh + 12, 4); memcpy(&o->rq_size, hh + 16, 4); }
    else { o->rq_data = X_M32(h + 4); o->rq_format = X_M32(h + 12); o->rq_size = X_M32(h + 16); }
    static const unsigned ts[5] = { 0, 1, 3, 4, 5 };
    for (unsigned i = 0; i < 5; ++i) o->rq_ts[i] = xd3d_texture_state(stage, ts[i]);
    if (X_FMT_FORMAT(o->rq_format) == 0x0B && !(o->rq_pal = palette_for(stage))) o->rq = 0;
    if (o->rq && (o->rq_format == 0x08810B29u || o->rq_format == 0x05610E29u || o->rq_format == 0x06510E29u)) vi_stage(o);   /* port (12-24): VITA BUTTON ICONS: P8 256 x 256, DXT3 64 x 32 / 32 x 64 */
    if (dpl_glow_real && g_glr_n && (o->rq_glr = (uint8_t)glr_stage(stage)) == GLR_BB) o->rq_size = glr_bb_size(o->rq_size);   /* gxm31; gxm106 */
    if (o->rq_size) { uint32_t w_, h_; o->movie = shadow_of(o->rq_data, &w_, &h_); }   /* gxm72 (M6-12, F2): a movie surface (linear): the buffer of the
                                                        * picture this draw shows. At the bind it may be one step on, and not filled yet */
}
static int bind_texture(unsigned stage, rtex_t *o)
{
    const rtex_t rq = *o;                              /* the request (tex_request) */
    memset(o, 0, sizeof *o);
    if (!rq.rq) return bind_fallback(stage, o);
    if (rq.rq_glr) return glr_bind(stage, o, &rq);    /* gxm31 SPEED BLUR + GLOW REAL */
    {   /* gxm63 (F): a relaxed test first; the exchange (acquire + release, as before) only when a re-point is pending. The one
         * setter is dpl_render_movie_planes on another thread (the Bink HLE), a release store once per new shadow buffer:
         * which bind consumes it was already a matter of timing, and the consume path keeps its acquire. */
        uint32_t rp = __atomic_load_n(&g_tex_repoint, __ATOMIC_RELAXED) ? __atomic_exchange_n(&g_tex_repoint, 0u, __ATOMIC_ACQ_REL) : 0u;
        if (rp) for (int k = 0; k < TEX_HASH; ++k) if (g_tex[k].data == rp) g_tex[k].data = 0; }
    uint32_t h = rq.rq_h;
    uint32_t data = rq.rq_data, format = rq.rq_format, size = rq.rq_size;
    /* open addressing over 8 slots: two textures in use at once must not keep evicting each other (the
     * font and the movie did, each re-initialised on every draw) */
    int same;
    tex_t *t = tex_slot(data, format, size, &same);   /* gxm95 (gxm/textab.inc) */
    if (same && t->bad) return bind_fallback(stage, o);
    uint32_t fmt = X_FMT_FORMAT(format), mw = 0, mh = 0;
    SceGxmTextureFormat gf; int bpp, linear, dxt;
    if (xbox_to_gxm(fmt, &gf, &bpp, &linear, &dxt) < 0) {
        static uint8_t told[256];
        if (!told[fmt]) { told[fmt] = 1; RLOG("texture format 0x%02X not handled (hdr %08X)\n", fmt, h); }
        return bind_fallback(stage, o);
    }
    void *movie = linear ? shadow_of(data, &mw, &mh) : NULL;
    if (movie) movie = rq.movie ? rq.movie : shadow_idle(data);   /* gxm72: the one tex_request saw. None: the surface's first picture came after the
                                                        * record, and is being filled perhaps: black, as the surface was */
    uint32_t span = movie ? 0 : tex_span(format, size, bpp, linear, dxt);
    const uint8_t *src = movie ? NULL : (const uint8_t *)guest_span(0x80000000u | data, span);
    if (rq.rq > 1u && !movie) { const uint8_t *v = (const uint8_t *)dpl_vi_px(rq.rq - 1u, data); if (v) src = v; }   /* port (12-24): VITA BUTTON ICONS (a joined member brings its own data word: the game's texels) */
    if (!movie && !src) { RONCE("texture %08X (%u bytes) not contiguous in guest RAM\n", data, span); return bind_fallback(stage, o); }
    int fresh = !same;
    /* every 16 frames per texture: the fingerprints were 22-39 ms of a mission frame when every texture
     * drawn was checked every frame; streamed texels still show up, a few frames later */
    if (same && !movie && g_frame - t->checked >= 16) {
        t->checked = g_frame;
        rc_count(2, src, span, span <= 8192 ? ~0u : 512u);   /* gxm19 */
        if (tex_hash(src, span) != t->hash) {
            fresh = 1;
            if (g_tex_recopies++ < 40) RLOG("texture %08X fmt %02X changed in guest memory: copied again\n", data, fmt);
        } else if (g_copycheck && t->copy && tex_hash((const uint8_t *)t->copy, t->bytes) != t->chash) {
            fresh = 1;                                    /* nothing of ours writes a copy after making it */
            if (g_tex_clobbered++ < 60)
                RLOG("[fail] texture %08X fmt %02X%s: its GPU copy at %p..%p (%u bytes) changed after it was made - copied again\n",
                     data, fmt, (format & X_FMT_CUBEMAP) ? " (cube)" : "", t->copy, (uint8_t *)t->copy + t->bytes, t->bytes);
        }
    }
    if ((format & X_FMT_CUBEMAP) && g_cubedump > 0 && src) cube_dump(stage, h, data, format, size, src, span);
    if (same && (format & X_FMT_CUBEMAP) && t->cmode != (int)(g_cubemode | (g_cubefs << 4))) fresh = 1;   /* cubemode= / cubefs= changed */
    int cube = (format & X_FMT_CUBEMAP) && dxt && g_cubemode != 2;   /* stage_cube: the program samples it as a cube */
    if ((format & X_FMT_CUBEMAP) && !dxt) { RONCE("cube map %08X fmt 0x%02X is not DXT: not shown\n", data, fmt); return bind_fallback(stage, o); }
    /* r351: CAR REFLECTIONS off (dpl_menu.c) - every reflection cube samples the black fallback, so the reflection
     * adds nothing. The material hand edit's 0.0 for g_fReflectiveAmount never reached the cars' combiner (device
     * 10-29: the switch did nothing). */
    if (cube && dpl_reflections_off) return bind_fallback(stage, o);
    GLenum target = cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    if (!t->sname[stage]) t->sname[stage] = tex_name_take();   /* this stage's own name (tex_t); tex_sweep gives them back */
    if (!t->sname[stage]) return bind_fallback(stage, o);
    if (!t->name) t->name = t->sname[stage];                   /* the slot is in use */
    o->kind = 1; o->target = target; o->name = t->sname[stage]; o->owner = t;
    if (fresh) {
        tex_claim(t, same);                               /* gxm95 */
        gpu_free_later(t->copy);
        t->copy = NULL;
        t->data = data; t->format = format; t->size = size; t->bad = 1; t->swap = 0; t->cube = cube; t->cmode = (int)(g_cubemode | (g_cubefs << 4));
        t->amin_done = 0;                                 /* gxm46: worked out again when a draw asks */
        o->gf = gf; o->log_data = data; o->log_fmt = fmt;
        if (movie) {                                      /* the movie: planar YUV 4:2:0 (dpl_render_movie_planes) */
            o->init = 5; o->w = mw; o->h = mh; o->data = movie;
        } else if (cube) {
            /* six faces, +X -X +Y -Y +Z -Z on both sides; GXM's are consecutive (vitaGL lays its cube maps out
             * the same), each the top level only, block-reordered like a 2-D DXT texture (reflections need
             * no mips, and the Xbox pads each face's chain to 128 bytes) */
            uint32_t w = 1u << X_FMT_USIZE(format), hh = 1u << X_FMT_VSIZE(format);
            uint32_t mips = X_FMT_MIPS(format) ? X_FMT_MIPS(format) : 1;
            uint32_t face = xv_bc_level_bytes(w, hh, (unsigned)dxt), stride = cube_face_stride(w, hh, mips, dxt, bpp);
            t->hash = tex_hash(src, span); t->gspan = span;
            t->checked = g_frame;
            /* r349: the GPU steps from one face to the next by the face's whole mip chain rounded up to 4 KB, even for a
             * one-level cube (device 10-29, 128x128 DXT1: 8192 and 10936 apart read neighbouring memory - the cars' and
             * buildings' rainbow reflections; 12288 and 16384 clean). cubefs= overrides it (diagnosis). */
            unsigned lv = 1; for (uint32_t m = w > hh ? w : hh; m > 1; m >>= 1) ++lv;
            const uint32_t fs = g_cubefs >= face ? g_cubefs : (xv_bc_chain_bytes(w, hh, lv, (unsigned)dxt) + 4095u) & ~4095u;
            t->copy = tex_alloc(fs * 6u);
            if (!t->copy) { RLOG("cube map %08X: no GPU memory for a %u KB copy\n", data, (fs * 6u) >> 10); t->data = 0; return bind_fallback(stage, o); }
            if (fs > face) memset(t->copy, 0, fs * 6u);
            for (unsigned f = 0; f < 6; ++f) {
                uint8_t *dst = (uint8_t *)t->copy + f * fs;
                if (g_cubemode == 1 || xv_bc_reorder_range(dst, src + f * stride, w, hh, (unsigned)dxt, 0, ((w + 3) / 4) * ((hh + 3) / 4)) < 0)
                    memcpy(dst, src + f * stride, face);
            }
            t->bytes = fs * 6u;
            g_tex_copied_kb += t->bytes >> 10;
            { static unsigned n; if (n++ < 40) RLOG("cube copy %08X at %p..%p, faces %u bytes apart (frame %u)\n", data, t->copy, (uint8_t *)t->copy + t->bytes, fs, g_frame); }
            o->init = 4; o->data = t->copy; o->w = w; o->h = hh; o->mips = mips;
        } else {
            t->hash = tex_hash(src, span); t->gspan = span;
            t->checked = g_frame;
            uint32_t bytes = span;
            t->copy = dxt ? dxt_copy(src, 1u << X_FMT_USIZE(format), 1u << X_FMT_VSIZE(format),
                                     X_FMT_MIPS(format) ? X_FMT_MIPS(format) : 1, dxt, &bytes)
                          : tex_alloc(span);
            if (!t->copy) { RLOG("texture %08X: no GPU memory for a %u KB copy\n", data, span >> 10); t->data = 0; return bind_fallback(stage, o); }
            if (!dxt) memcpy(t->copy, src, span);
            t->bytes = bytes;
            g_tex_copied_kb += bytes >> 10;
            o->data = t->copy;
            if (linear) {
                uint32_t w = (size & 0xFFF) + 1, hh = ((size >> 12) & 0xFFF) + 1;
                uint32_t pitch = (((size >> 24) & 0xFF) + 1) * 64;
                /* the strided form only when the pitch isn't the natural one (width rounded to 8 texels):
                 * GXM takes YUV, palettized and compressed formats only as plain linear textures */
                o->w = w; o->h = hh; o->pitch = pitch;
                o->init = pitch == ((w + 7u) & ~7u) * (uint32_t)bpp / 8u ? 1 : 2;
            } else {
                uint32_t w = 1u << X_FMT_USIZE(format), hh = 1u << X_FMT_VSIZE(format);
                o->mips = X_FMT_MIPS(format) ? X_FMT_MIPS(format) : 1;
                o->init = 3;
                if (dxt) { o->w = w; o->h = hh; }
                else { o->w = hh; o->h = w; t->swap = 1; o->swapped = 1; }   /* transposed: see ps_text */
            }
        }
        if (!same && t->copy) tt_made(t);                 /* gxm95 */
        if (t->copy) t->chash = tex_hash((const uint8_t *)t->copy, t->bytes);   /* the copy as made (g_copycheck) */
        t->bad = 0;                                       /* exec_tex marks it again if GXM refuses the texture */
        t->gen++;                                         /* every stage's name sets itself up again (below) */
        tex_ini_t *in = &t->ini;
        in->init = o->init; in->swapped = o->swapped; in->gf = o->gf; in->w = o->w; in->h = o->h; in->mips = o->mips;
        in->pitch = o->pitch; in->log_data = o->log_data; in->log_fmt = o->log_fmt; in->data = o->data;
    }
    if (t->sgen[stage] != t->gen) {                       /* this stage's name: not yet set up for this texture */
        const tex_ini_t *in = &t->ini;
        t->sgen[stage] = t->gen;
        o->init = in->init; o->swapped = in->swapped; o->gf = in->gf; o->w = in->w; o->h = in->h; o->mips = in->mips;
        o->pitch = in->pitch; o->log_data = in->log_data; o->log_fmt = in->log_fmt; o->data = in->data;
    } else {
        o->init = 0;
    }
    if (fmt == 0x0B && !(o->palette = rq.rq_pal)) return bind_fallback(stage, o);   /* copied by tex_request */
    /* a movie texture shows the buffer its draw was recorded with (dpl_render_movie_planes) */
    o->movie = movie;
    /* Sampler state, every bind, straight into the control words (as Xita does): vitaGL's glTexParameteri
     * applies only to textures whose storage vitaGL allocated, which these are not.
     * D3DTSS indices of XDK 4xxx+: 0 ADDRESSU 1 ADDRESSV 3 MAG 4 MIN 5 MIP; D3DTEXF_POINT = 1. */
    uint32_t au = rq.rq_ts[t->swap ? 1 : 0], av = rq.rq_ts[t->swap ? 0 : 1];   /* captured by tex_request */
    uint32_t mag = rq.rq_ts[2], mn = rq.rq_ts[3], mip = rq.rq_ts[4];
    o->ua = cube ? SCE_GXM_TEXTURE_ADDR_CLAMP : gxm_wrap(au);
    o->va = cube ? SCE_GXM_TEXTURE_ADDR_CLAMP : gxm_wrap(av);
    o->mag = mag == 1 ? SCE_GXM_TEXTURE_FILTER_POINT : SCE_GXM_TEXTURE_FILTER_LINEAR;
    o->min = mn == 1 ? SCE_GXM_TEXTURE_FILTER_POINT : SCE_GXM_TEXTURE_FILTER_LINEAR;
    o->mipf = X_FMT_MIPS(format) > 1 && !cube ? (mip == 2 ? 2 : 1) : 0;
    return 1;
}

/* A recorded texture stage onto texture unit `stage` (vitaGL's thread). */
/* gxm93: the small copy's texture (black until the first copy) and its framebuffer; the render thread. In mid-frame no draw goes into it: the game's target is
 * bound again at once, so its open scene goes on */
static void wet_make(void)
{
    if (g_wet_tex || g_wet_bad) return;
    glGenTextures(1, &g_wet_tex);
    glBindTexture(GL_TEXTURE_2D, g_wet_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, WET_W, WET_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);   /* zeroed */
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &g_wet_fbo);
    if (!g_wet_tex || !g_wet_fbo) { g_wet_bad = 1; RLOG("[fail] ROAD REFLECTIONS: no texture / framebuffer name (%u / %u): the road reflects black\n", g_wet_tex, g_wet_fbo); return; }
    glBindFramebuffer(GL_FRAMEBUFFER, g_wet_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_wet_tex, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    RLOG("ROAD REFLECTIONS (gxm93): the copy %dx%d (texture %u, framebuffer %u)\n", WET_W, WET_H, g_wet_tex, g_wet_fbo);
}
static void env_make(void)                 /* port (12-26) CAR REFLECTIONS: as wet_make */
{
    if (g_env_tex || g_env_bad) return;
    glGenTextures(1, &g_env_tex);
    glBindTexture(GL_TEXTURE_2D, g_env_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, WET_W, WET_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);   /* zeroed */
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &g_env_fbo);
    if (!g_env_tex || !g_env_fbo) { g_env_bad = 1; RLOG("[fail] CAR REFLECTIONS: no texture / framebuffer name (%u / %u): the cars mirror nothing\n", g_env_tex, g_env_fbo); return; }
    glBindFramebuffer(GL_FRAMEBUFFER, g_env_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_env_tex, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    RLOG("CAR REFLECTIONS (port 12-26): the copy %dx%d (texture %u, framebuffer %u)\n", WET_W, WET_H, g_env_tex, g_env_fbo);
}
static GLuint g_cloud_tex;                /* gxm97 RAIN: our cloud picture (gxm/rain.inc) */
static void cloud_make(void);
static void exec_tex(unsigned stage, const rtex_t *o)
{
    glActiveTexture(GL_TEXTURE0 + stage);
    if (__builtin_expect(g_wet_now, 0) && stage == 1u) {
        if (g_wet_now == 3) { glBindTexture(GL_TEXTURE_2D, g_env_tex ? g_env_tex : g_tex_fallback); return; }   /* port (12-26) */
        if (g_wet_now == 2) { cloud_make(); glBindTexture(GL_TEXTURE_2D, g_cloud_tex ? g_cloud_tex : g_tex_fallback); return; }   /* gxm97 */
        wet_make(); glBindTexture(GL_TEXTURE_2D, g_wet_tex ? g_wet_tex : g_tex_fallback); return; }   /* gxm93: the wet program's tex1 */
    if (!o->kind) {
        glBindTexture(GL_TEXTURE_2D, g_tex_fallback);
        glBindTexture(GL_TEXTURE_CUBE_MAP, g_cube_fallback);   /* whichever sampler the program declares */
        return;
    }
    glBindTexture(o->target, o->name);
    SceGxmTexture *gx = vglGetGxmTexture(o->target);
    rtex_t fix;
    if (!o->init && o->owner && !o->movie && g_defer_tex) {
        /* the name's descriptor must still be over its texture's copy: the cars' / windows' / wet road's
         * reflection cube showed other textures' texels (pink and rainbow blocks) after a while with no new
         * copy made and the copy's bytes unchanged (copycheck), and a re-copy always cleared it - so the
         * descriptor had been pointed elsewhere. Logged (what it pointed at) and set up again from the slot. */
        const tex_t *ow = (const tex_t *)o->owner;
        const tex_ini_t *in = &ow->ini;
        const void *now = sceGxmTextureGetData(gx);
        if (in->data && in->init != 5 && now != in->data) {
            if (g_tex_repaired++ < 40) {
                uint32_t other = 0;
                for (unsigned k = 0; k < TEX_HASH && !other; ++k)
                    if (g_tex[k].copy && (const uint8_t *)now >= (const uint8_t *)g_tex[k].copy
                        && (const uint8_t *)now < (const uint8_t *)g_tex[k].copy + g_tex[k].bytes) other = g_tex[k].data;
                RLOG("[fail] texture %08X fmt %02X (name %u, stage %u%s): its GXM descriptor pointed at %p, not its copy %p (inside texture %08X's copy%s) - set up again\n",
                     in->log_data, in->log_fmt, o->name, stage, in->init == 4 ? ", cube" : "", now, in->data, other, other ? "" : ": none");
            }
            fix = *o;
            fix.init = in->init; fix.swapped = in->swapped; fix.gf = in->gf; fix.w = in->w; fix.h = in->h; fix.mips = in->mips;
            fix.pitch = in->pitch; fix.log_data = in->log_data; fix.log_fmt = in->log_fmt; fix.data = in->data;
            o = &fix;
        }
    }
    if (o->init) {
        int err = 0;
        switch (o->init) {
        case 1: err = sceGxmTextureInitLinear(gx, o->data, o->gf, o->w, o->h, 0); break;
        case 2: err = sceGxmTextureInitLinearStrided(gx, o->data, o->gf, o->w, o->h, o->pitch); break;
        case 3: err = sceGxmTextureInitSwizzled(gx, o->data, o->gf, o->w, o->h, o->mips); break;
        case 4: err = sceGxmTextureInitCube(gx, o->data, o->gf, o->w, o->h, 1);
                { static unsigned n; if (n++ < 6) RLOG("cube map %08X fmt %02X %ux%u, %u mips on the Xbox: bound as a GXM cube (%d)\n", o->log_data, o->log_fmt, o->w, o->h, o->mips, err); }
                break;
        case 5: err = sceGxmTextureInitLinear(gx, o->data, SCE_GXM_TEXTURE_FORMAT_YUV420P3_CSC0, o->w, o->h, 0); break;
        }
        if (err < 0) {
            RLOG("texture init failed 0x%08X (fmt 0x%02X, %ux%u)\n", err, o->log_fmt, o->w, o->h);
            if (o->owner) ((tex_t *)o->owner)->bad = 1;
            glBindTexture(GL_TEXTURE_2D, g_tex_fallback);
            glBindTexture(GL_TEXTURE_CUBE_MAP, g_cube_fallback);
            return;
        }
        { static unsigned n; if (n++ < 24) RLOG("texture %08X fmt %02X %ux%u%s -> GXM data %p format %08X %ux%u\n", o->log_data, o->log_fmt,
              o->swapped ? o->h : o->w, o->swapped ? o->w : o->h, o->swapped ? " (transposed)" : "", sceGxmTextureGetData(gx),
              (unsigned)sceGxmTextureGetFormat(gx), sceGxmTextureGetWidth(gx), sceGxmTextureGetHeight(gx)); }
    }
    if (o->palette) sceGxmTextureSetPalette(gx, o->palette);
    if (o->movie) sceGxmTextureSetData(gx, o->movie);
    sceGxmTextureSetUAddrMode(gx, o->ua);
    sceGxmTextureSetVAddrMode(gx, o->va);
    sceGxmTextureSetMagFilter(gx, o->mag);
    sceGxmTextureSetMinFilter(gx, o->min);
    if (o->mipf) sceGxmTextureSetMipFilter(gx, o->mipf == 2 ? SCE_GXM_TEXTURE_MIP_FILTER_ENABLED : SCE_GXM_TEXTURE_MIP_FILTER_DISABLED);
    if (g_cubemip && o->target == GL_TEXTURE_CUBE_MAP && o->name != g_cube_fallback)   /* rtrig.txt cubemip=N (diagnosis) */
        sceGxmTextureSetMipmapCount(gx, (uint32_t)g_cubemip);
    if (g_texpeek_n && g_exec_ps == g_texpeek_ps && stage == g_texpeek_stage) {
        /* rtrig.txt texpeek=<ps hex>,<stage>: what the GPU is given for that stage, the next 4 binds (the road's
         * reflection, ps 00312C00 stage 1, showed rainbow blocks with a clean copy) */
        g_texpeek_n--;
        const uint32_t *cw = (const uint32_t *)gx;
        const uint8_t *dp = (const uint8_t *)sceGxmTextureGetData(gx);
        const tex_t *ow = (const tex_t *)o->owner;
        RLOG("texpeek ps %08X stage %u: name %u target %s, control words %08X %08X %08X %08X; data %p (%ux%u, %u mips, fmt %08X); "
             "slot %08X copy %p (%u bytes, init %u); first bytes %02X%02X%02X%02X %02X%02X%02X%02X, copy's %02X%02X%02X%02X %02X%02X%02X%02X\n",
             g_exec_ps, stage, o->name, o->target == GL_TEXTURE_CUBE_MAP ? "cube" : "2D", cw[0], cw[1], cw[2], cw[3], dp,
             sceGxmTextureGetWidth(gx), sceGxmTextureGetHeight(gx), sceGxmTextureGetMipmapCount(gx), (unsigned)sceGxmTextureGetFormat(gx),
             ow ? ow->data : 0, ow ? ow->copy : NULL, ow ? ow->bytes : 0, ow ? ow->ini.init : 0,
             dp ? dp[0] : 0, dp ? dp[1] : 0, dp ? dp[2] : 0, dp ? dp[3] : 0, dp ? dp[4] : 0, dp ? dp[5] : 0, dp ? dp[6] : 0, dp ? dp[7] : 0,
             ow && ow->copy ? ((const uint8_t *)ow->copy)[0] : 0, ow && ow->copy ? ((const uint8_t *)ow->copy)[1] : 0,
             ow && ow->copy ? ((const uint8_t *)ow->copy)[2] : 0, ow && ow->copy ? ((const uint8_t *)ow->copy)[3] : 0,
             ow && ow->copy ? ((const uint8_t *)ow->copy)[4] : 0, ow && ow->copy ? ((const uint8_t *)ow->copy)[5] : 0,
             ow && ow->copy ? ((const uint8_t *)ow->copy)[6] : 0, ow && ow->copy ? ((const uint8_t *)ow->copy)[7] : 0);
    }
}

/* ---- render state --------------------------------------------------------------------------------- */

static GLenum gl_blend(uint32_t v)        /* NV2A blend factors are GL's */
{
    switch (v) {
    case 0: return GL_ZERO; case 1: return GL_ONE;
    case 0x300: case 0x301: case 0x302: case 0x303: case 0x304: case 0x305: case 0x306: case 0x307: case 0x308:
        return (GLenum)v;
    case 0x8001: RONCE("constant-colour blend approximated\n"); return GL_ONE;      /* no constant colour on GXM */
    case 0x8002: return GL_ZERO;
    case 0x8003: return GL_ONE;
    case 0x8004: return GL_ZERO;
    default: return GL_ONE;
    }
}

/* What apply_state last gave vitaGL, so a draw only sends what changed: every GL state call was made on every
 * draw (~12 a draw, a thousand draws a frame in the city). gs_invalidate() after anything else that sets GL
 * state (clears, the masked-clear quad) and at each frame's start; DPL_GL_SHADOW=0 sends everything always. */
static struct {
    int valid;
    int blend; GLenum bsrc, bdst, beq;
    int depth; GLenum dfunc; int dmask; uint32_t cmask;
    int cull; GLenum front;
    int stencil; GLenum sfunc; GLint sref; GLuint srmask; GLenum sop[3]; GLuint swmask;
    int vp[4]; float dr[2];
    float hp[2];                      /* gxm106 */
    int po; float pof, pou;
    int two;                          /* gxm105 (read only while stencil) */
} g_gs;
static void gs_invalidate(void) { g_gs.valid = 0; }

/* The viewport is also the clip. D3DDevice_SetViewport (0x295110, replaced by Xita's HLE) ends with
 * SetScissors(0, FALSE, NULL) (0x295820), which sets the NV2A's window clip (method 0x2C0) to the viewport, and
 * the NV2A draws no pixel outside it. GXM clips nothing sideways, so the city - its camera made for the in-game
 * letterbox viewport (0,60 640x360) - drew into the bars above and below it, which the Xbox and the prototype
 * port leave black. vitaGL's scissor is two stencil-mask passes each time it changes (update_scissor_test), so
 * it changes only when the clip does: off for a viewport covering the target, the viewport otherwise; clears
 * take their own rectangle (the NV2A clears the clear rectangle, not the clip). Everything that sets GL's
 * scissor goes through these, so g_sc_* is what vitaGL has. */
static int g_sc_on = -1, g_sc[4];         /* -1: not known */
static unsigned g_sc_changes;             /* scissor changes since the last stats line (each a mask update) */
static void sc_off(void)
{
    if (g_sc_on != 0) { glDisable(GL_SCISSOR_TEST); g_sc_on = 0; g_sc_changes++; }
}
static void sc_set(int x, int y, int w, int h)   /* GL coordinates (row 0 at the bottom) */
{
    if (g_sc_on != 1) { glEnable(GL_SCISSOR_TEST); g_sc_on = 1; g_sc[2] = -1; }
    if (g_sc[0] != x || g_sc[1] != y || g_sc[2] != w || g_sc[3] != h) {
        glScissor(x, y, w, h);
        g_sc[0] = x; g_sc[1] = y; g_sc[2] = w; g_sc[3] = h;
        g_sc_changes++;
    }
}
/* a rectangle of the target (pixels, row 0 at the top, as the viewports) as the clip */
static void sc_rect(int x, int y, int w, int h)
{
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    /* bounded by the part of the target shown (the render scale): a draw spilling past it is not seen */
    int x1 = x + w > g_rvw ? g_rvw : x + w, y1 = y + h > g_rvh ? g_rvh : y + h;
    if (x0 == 0 && y0 == 0 && x1 >= g_rvw && y1 >= g_rvh) { sc_off(); return; }
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    sc_set(x0, g_th - y1, x1 - x0, y1 - y0);
}

/* The viewport's depth range as drawn: D3D MinZ / MaxZ, 0..1 when it is not a range. */
static void vp_depth(float *mn, float *mx)
{
    *mn = xd3d_state.vp_minz; *mx = xd3d_state.vp_maxz;
    if (!(*mx > *mn)) { *mn = 0.0f; *mx = 1.0f; }
}

/* The NV2A's depth clip (D3DDevice_SetDepthClipPlanes: near and far in depth-buffer units, 0..0xFFFFFF for
 * DPL's D24S8; flags 1 = the planes for vertex programs): pixels whose window depth is outside [near, far]
 * are not drawn. DPL's low-detail city shell classes (0x257EA0 -> 0x249D00) move near to the depth 200 units
 * out before their draws and put it back after (0x257F27): that hides the shells where the detailed regions
 * are drawn ("Hyperlow near cull"). Xita kept the values and nothing used them, so the shells came through up
 * to the camera, over the detailed buildings - the blurry walls (2026-10-19, census blurwall_1 / bw_*: skipvs
 * 00314840 showed the detailed facade behind). Done without a discard (that would cost the SGX its early
 * depth test): the window [a, b] of z/w is stretched over GXM's [0, 1] by the zclip program variant (vs_zclip),
 * GXM's own clipping cuts the rest, and state_capture's depth range maps it back. Returns 0 when nothing is
 * clipped, 1 with zc = (a, 1 / (b - a)), -1 when nothing is left to draw. rtrig.txt zclip=0: off. */
static int zclip_window(float mn, float mx, float zc[2])
{
    const xd3d_state_t *s = &xd3d_state;
    if (!g_zclip || (s->clip_flags & 3u) != 1u) return 0;
    const float zmax = 16777215.0f, span = mx - mn;
    float a = (s->clip_near / zmax - mn) / span;
    float b = s->clip_far > 0.0f ? (s->clip_far / zmax - mn) / span : 1.0f;
    if (a < 0.0f) a = 0.0f;
    if (b > 1.0f) b = 1.0f;
    if (a <= 1.0e-6f && b >= 1.0f - 1.0e-6f) return 0;
    if (!(b > a + 1.0e-7f)) return -1;
    zc[0] = a; zc[1] = 1.0f / (b - a);
    return 1;
}
/* gxm/recside.inc (dpl_rec_fast): the head's window kept for this draw's state_capture (nothing between them changes
 * the viewport or the clip planes; ok is cleared when it is taken) */
static struct { int ok, zcl; float zc[2]; } g_zcl_pre;
static int zclip_pre(void)
{
    float mn, mx;
    vp_depth(&mn, &mx);
    g_zcl_pre.zcl = zclip_window(mn, mx, g_zcl_pre.zc);
    g_zcl_pre.ok = 1;
    return g_zcl_pre.zcl;
}
static int zclip_now(void)
{
    float mn, mx, zc[2];
    vp_depth(&mn, &mx);
    return zclip_window(mn, mx, zc);
}

/* gxm105: a draw recorded inside the walk (state_capture, its fields above are done): a volume takes both faces */
static __attribute__((noinline)) void v2_state(rstate_t *o, uint32_t cull)
{
    int cnt = 0, ok = 1;
    for (unsigned k = 1; k < 3; ++k) {           /* (sop[0], the test failed: never, it is ALWAYS) */
        if (o->sop[k] == GL_INCR_WRAP || o->sop[k] == GL_DECR_WRAP) cnt = 1; else if (o->sop[k] != GL_KEEP) ok = 0;
    }
    if (ok && cnt && o->depth && !o->dmask && !o->cmask && o->stencil && o->sfunc == GL_ALWAYS && (o->swmask & 0xFFu) == 0xFFu && cull == 0x900u) {
        o->two = o->front == GL_CCW ? 1 : 2; o->cull = 0;   /* front: the faces today's culling leaves */
        return;
    }
    if (!g_v2_bad++) RLOG("[fail] shadow shapes in one pass: a draw in the walk is no wrapping volume (cull %03X, depth %d%d, colour %08X, stencil %d func %X ops %X %X): from the next frame both walks run again\n",
                          (unsigned)cull, o->depth, o->dmask, (unsigned)o->cmask, o->stencil, (unsigned)o->sfunc, (unsigned)o->sop[1], (unsigned)o->sop[2]);
}
/* gxm106: half a pixel. The game lays the quads of its blur and glow half a pixel up and left (D3D's pixels have their centres on whole numbers); the Xbox's SetViewport puts 0.53 back
 * (NV2A viewport offset 64.53125 for a 128 target, read out of the user's xemu snapshot), ours does not. For a picture nobody sees it; the chain hands its targets round up to ten times a frame, so its light
 * crept up and left by half a texel (4 pixels of 960) a pass, and each target's last column and row stayed black: the dark line at the picture's right and bottom edge. So a draw into a target of ours, and one
 * that lays a target over the frame, gets its viewport moved by half a guest pixel. No other draw. Over the frame the game counts in rows of the part it draws (clip offset 1 / 335 for 480 x 0.7 rows). */
static void glr_half(rstate_t *o)
{
    const float sx = xd3d_state.bb_scale_x, sy = xd3d_state.bb_scale_y; const int part = !g_glr_rec && sx > 0.0f && sx <= 1.0f && sy > 0.0f && sy <= 1.0f;
    o->hp[0] = 0.5f * g_sx / (part ? sx : 1.0f); o->hp[1] = 0.5f * g_sy / (part ? sy : 1.0f);
}
/* The draw's GL state from the D3D state, on the game's thread (the mapping and switches it reads live here). */
static void state_capture(rstate_t *o)
{
    const xd3d_state_t *s = &xd3d_state;
    o->blend = s->alpha_blend != 0;
    if (o->blend) {
        o->bsrc = gl_blend(s->src_blend); o->bdst = gl_blend(s->dst_blend);
        o->beq = s->blend_op == 0x800A ? GL_FUNC_SUBTRACT : s->blend_op == 0x800B ? GL_FUNC_REVERSE_SUBTRACT
               : s->blend_op == 0x8007 ? GL_MIN : s->blend_op == 0x8008 ? GL_MAX : GL_FUNC_ADD;
    }
    o->depth = s->z_enable && !g_noz && !g_glr_rec;   /* gxm31: a target of ours is drawn without depth (full-screen passes) */
    o->dfunc = s->z_func >= 0x200 && s->z_func <= 0x207 ? (GLenum)s->z_func : GL_LEQUAL;
    o->dmask = s->z_write && !g_glr_rec ? 1 : 0;
    o->cmask = s->color_mask;
    /* Xbox CullMode: 0 none, 0x900 CW, 0x901 CCW (faces of that winding are culled). D3D's screen space is
     * y-down; this mapping is checked against the picture, DPL_CULL_FLIP=1 swaps it. */
    static int flip = -1;
    if (flip < 0) { const char *e = getenv("DPL_CULL_FLIP"); flip = e && atoi(e) == 1; }
    o->cull = s->cull == 0x900 || s->cull == 0x901;
    o->front = ((s->cull == 0x901) ^ flip) ? GL_CW : GL_CCW;
    /* Stencil, from Xita's tracked NV2A state (xv_stencil: func 0..7 = NEVER..ALWAYS, ops in GXM order).
     * DPL needs it: its shadows mark the stencil, then one quad over the viewport darkens where it is set -
     * without the test that quad darkened the whole picture. */
    static const GLenum ops[8] = { GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP };
    const xv_stencil *st = &s->stencil;
    o->stencil = st->enabled != 0 && !g_glr_rec;
    o->sfunc = GL_NEVER + (st->func & 7); o->sref = (GLint)st->ref; o->srmask = st->read_mask;
    o->sop[0] = ops[st->fail & 7]; o->sop[1] = ops[st->depth_fail & 7]; o->sop[2] = ops[st->pass & 7];
    o->swmask = st->write_mask;
    o->two = 0;
    if (__builtin_expect(g_v2_on, 0)) v2_state(o, s->cull);   /* gxm105 */
    /* viewport: guest back-buffer pixels -> display; D3D depth 0..1 passes through (z_port 0, z_scale 1
     * for MinZ 0, MaxZ 1: glDepthRangef(2 MinZ - MaxZ, MaxZ)) */
    int vx, vw, vy, vh;
    if (dpl_rec_fast) {                       /* gxm/recside.inc: lroundf inline (the same results) */
        vx = g_ox + round_half_away(s->vp_x * g_sx); vw = round_half_away(s->vp_w * g_sx);
        vy = g_oy + round_half_away(s->vp_y * g_sy); vh = round_half_away(s->vp_h * g_sy);
    } else {
        vx = g_ox + (int)lroundf(s->vp_x * g_sx); vw = (int)lroundf(s->vp_w * g_sx);
        vy = g_oy + (int)lroundf(s->vp_y * g_sy); vh = (int)lroundf(s->vp_h * g_sy);
    }
    if (vw <= 0 || vh <= 0) { vx = g_ox; vy = g_oy; vw = (int)(640 * g_sx); vh = (int)(480 * g_sy); }
    o->vp[0] = vx; o->vp[1] = vy; o->vp[2] = vw; o->vp[3] = vh;
    o->hp[0] = o->hp[1] = 0.0f;                /* gxm106 */
    float mn, mx;
    vp_depth(&mn, &mx);
    if (g_zcl_pre.ok) {                       /* the head's (zclip_pre); zc is written only for a window, as zclip_window does */
        g_zcl_pre.ok = 0;
        o->zclip = g_zcl_pre.zcl;
        if (o->zclip > 0) { o->zc[0] = g_zcl_pre.zc[0]; o->zc[1] = g_zcl_pre.zc[1]; }
    } else o->zclip = zclip_window(mn, mx, o->zc);
    if (o->zclip > 0) {                       /* the zclip program's [0, 1] is z/w in [a, b]: the depths of [a, b] */
        float a = o->zc[0], b = a + 1.0f / o->zc[1], span = mx - mn;
        mx = mn + span * b; mn = mn + span * a;
        g_zclip_draws++; g_zclip_last[0] = a; g_zclip_last[1] = b;
    }
    o->dr[0] = 2.0f * mn - mx; o->dr[1] = mx;
    /* gxm23: the polygon offset (NV2A POLY_OFFSET_FILL_ENABLE, SCALE_FACTOR, BIAS as written); exactly 0 0 0 when off, so
     * records that differ only in an unused value still compare equal (draw merging) */
    o->po = 0; o->pof = o->pou = 0.0f;
    /* only with the depth test on (without it a bias changes nothing, and the record stays 0 0 0 for merging); line /
     * point primitives are cleared in xd3d_r_draw, which also counts and logs (the port's static pass, R424).
     * DPL's two writers (0x268A04 per draw): decal clones units -101, factor -1.7; large type-0x10 sector tiles units
     * +25, factor +1 - units in Z24 steps (D24S8), about one float step of GXM's DF32M depth in [0.5, 1).
     * gxm24: the units and the slope scaled apart (dpl_zbias_u / dpl_zbias_f); VIEWPORT puts the units into the depth
     * range (o->dr, so draw merging still compares them), TEST: DECALS ON TOP takes the decals out of the depth test */
    if (dpl_vol_bias > 0 && dpl_vol_bias < 7 && o->depth && !o->dmask && !o->cmask && o->stencil) {   /* gxm79 (above k_vb) */
        int vol = 0;
        for (unsigned k = 1; k < 3; ++k)
            vol |= o->sop[k] == GL_INCR || o->sop[k] == GL_DECR || o->sop[k] == GL_INCR_WRAP || o->sop[k] == GL_DECR_WRAP;
        if (vol) {
            const float off = k_vb[dpl_vol_bias] / 16777215.0f;
            o->dr[0] += off; o->dr[1] += off;
            __atomic_fetch_add(&g_vb_draws, 1u, __ATOMIC_RELAXED);
        }
    }
    g_zb_pre.applied = 0;
    if (dpl_zbias > 0 && o->depth && (s->po_enable & 4u) && (s->po_factor != 0.0f || s->po_units != 0.0f)) {
        static const float k_u[6] = { 1.0f, 4.0f, 16.0f, 64.0f, 256.0f, 1024.0f }, k_f[6] = { 0.0f, 1.0f, 4.0f, 16.0f, 64.0f, 256.0f };
        const float su = k_u[dpl_zbias_u < 0 ? 0 : dpl_zbias_u > 5 ? 5 : dpl_zbias_u];
        const float sf = k_f[dpl_zbias_f < 0 ? 0 : dpl_zbias_f > 5 ? 5 : dpl_zbias_f];
        /* what the bias changes, kept for xd3d_r_draw: points / lines (it knows the primitive) get it all back */
        g_zb_pre.applied = 1; g_zb_pre.dfunc = o->dfunc; g_zb_pre.dmask = o->dmask;
        g_zb_pre.dr[0] = o->dr[0]; g_zb_pre.dr[1] = o->dr[1];
        if (dpl_zbias >= 3) {                 /* TEST: DECALS ON TOP (the tiles keep GXM mode) */
            if (s->po_units < 0.0f) { o->dfunc = GL_ALWAYS; o->dmask = 0; return; }
        }
        o->po = 1; o->pof = s->po_factor * sf; o->pou = s->po_units * su;
        /* a non-zero slope under one is one: GXM takes whole numbers (xgl rounds, vitaGL truncates), and D3DRS_ZBIAS 1 / 2's
         * -0.25 / -0.5 would lose the slope term that keeps a decal on a wall seen edge-on (not exact; DPL never uses ZBias) */
        if (o->pof != 0.0f && o->pof > -1.0f && o->pof < 1.0f) o->pof = o->pof < 0.0f ? -1.0f : 1.0f;
        if (dpl_zbias == 2) {                 /* VIEWPORT: z_port += units / 0xFFFFFF (glDepthRangef's two ends both move) */
            const float off = o->pou / 16777215.0f;
            o->dr[0] += off; o->dr[1] += off;
            o->pou = 0.0f;
            if (o->pof == 0.0f) o->po = 0;    /* slope x0: nothing for GXM (0 0 0 as when off) */
        }
    }
}

/* A recorded state onto vitaGL, sending only what differs from the shadow (vitaGL's thread). */
static void state_apply(const rstate_t *o)
{
    static int shadow = -1;
    if (shadow < 0) { const char *e = getenv("DPL_GL_SHADOW"); shadow = !(e && !atoi(e)); }
    int all = !shadow || !g_gs.valid;
    g_gs.valid = 1;
    if (o->blend) {
        if (all || !g_gs.blend) glEnable(GL_BLEND);
        if (all || !g_gs.blend || o->bsrc != g_gs.bsrc || o->bdst != g_gs.bdst) glBlendFunc(o->bsrc, o->bdst);
        if (all || !g_gs.blend || o->beq != g_gs.beq) glBlendEquation(o->beq);
        g_gs.blend = 1; g_gs.bsrc = o->bsrc; g_gs.bdst = o->bdst; g_gs.beq = o->beq;
    } else {
        if (all || g_gs.blend) glDisable(GL_BLEND);
        g_gs.blend = 0;
    }
    if (o->depth) {
        if (all || !g_gs.depth) glEnable(GL_DEPTH_TEST);
        if (all || !g_gs.depth || o->dfunc != g_gs.dfunc) glDepthFunc(o->dfunc);
        g_gs.depth = 1; g_gs.dfunc = o->dfunc;
    } else {
        if (all || g_gs.depth) glDisable(GL_DEPTH_TEST);
        g_gs.depth = 0;
    }
    if (all || o->dmask != g_gs.dmask) glDepthMask(o->dmask ? GL_TRUE : GL_FALSE);
    g_gs.dmask = o->dmask;
    if (o->po) {                              /* gxm23: GXM's depth bias (xgl rounds to whole numbers) */
        if (all || !g_gs.po) glEnable(GL_POLYGON_OFFSET_FILL);
        if (all || !g_gs.po || o->pof != g_gs.pof || o->pou != g_gs.pou) glPolygonOffset(o->pof, o->pou);
        g_gs.po = 1; g_gs.pof = o->pof; g_gs.pou = o->pou;
    } else {
        if (all || g_gs.po) glDisable(GL_POLYGON_OFFSET_FILL);
        g_gs.po = 0;
    }
    uint32_t m = o->cmask;
    if (all || m != g_gs.cmask) glColorMask((m >> 16) & 1, (m >> 8) & 1, m & 1, (m >> 24) & 1);
    g_gs.cmask = m;
    if (o->cull) {
        if (all || !g_gs.cull) { glEnable(GL_CULL_FACE); glCullFace(GL_BACK); }
        if (all || !g_gs.cull || o->front != g_gs.front) glFrontFace(o->front);
        g_gs.cull = 1; g_gs.front = o->front;
    } else {
        if (all || g_gs.cull) glDisable(GL_CULL_FACE);
        g_gs.cull = 0;
    }
    if (o->stencil) {
        if (all || !g_gs.stencil) glEnable(GL_STENCIL_TEST);
        if (all || !g_gs.stencil || o->sfunc != g_gs.sfunc || o->sref != g_gs.sref || o->srmask != g_gs.srmask)
            glStencilFunc(o->sfunc, o->sref, o->srmask);
        if (all || !g_gs.stencil || o->sop[0] != g_gs.sop[0] || o->sop[1] != g_gs.sop[1] || o->sop[2] != g_gs.sop[2] || o->two != g_gs.two) {
            glStencilOp(o->sop[0], o->sop[1], o->sop[2]);
            if (o->two) xgl_stencil_two(o->two);   /* gxm105 (glStencilOp puts both faces on the same ops) */
        }
        if (all || !g_gs.stencil || o->swmask != g_gs.swmask) glStencilMask(o->swmask);
        g_gs.stencil = 1; g_gs.sfunc = o->sfunc; g_gs.sref = o->sref; g_gs.srmask = o->srmask;
        g_gs.sop[0] = o->sop[0]; g_gs.sop[1] = o->sop[1]; g_gs.sop[2] = o->sop[2]; g_gs.swmask = o->swmask; g_gs.two = o->two;
    } else {
        if (all || g_gs.stencil) glDisable(GL_STENCIL_TEST);
        g_gs.stencil = 0;
    }
    /* in vitaGL each of the two sets the whole GXM viewport (scale and offset, x y z): sent together */
    /* gxm26 B5: the four ints compared inline (no libc memcmp call a draw) */
    if (all || o->vp[0] != g_gs.vp[0] || o->vp[1] != g_gs.vp[1] || o->vp[2] != g_gs.vp[2] || o->vp[3] != g_gs.vp[3]
        || o->dr[0] != g_gs.dr[0] || o->dr[1] != g_gs.dr[1] || o->hp[0] != g_gs.hp[0] || o->hp[1] != g_gs.hp[1]) {
        glDepthRangef(o->dr[0], o->dr[1]);
        glViewport(o->vp[0], g_th - (o->vp[1] + o->vp[3]), o->vp[2], o->vp[3]);
        if (o->hp[0] != 0.0f || o->hp[1] != 0.0f) xgl_viewport_shift(o->hp[0], o->hp[1]);   /* gxm106 (glViewport puts it back to 0) */
        memcpy(g_gs.vp, o->vp, sizeof o->vp); g_gs.dr[0] = o->dr[0]; g_gs.dr[1] = o->dr[1]; g_gs.hp[0] = o->hp[0]; g_gs.hp[1] = o->hp[1];
    }
    if (g_vpclip) sc_rect(o->vp[0], o->vp[1], o->vp[2], o->vp[3]);   /* the NV2A's window clip (sc_rect) */
    else sc_off();
}

/* ---- vertices ------------------------------------------------------------------------------------- */

static GLuint g_vbo[4], g_ibo;
static uint16_t *g_quad_idx;               /* triangle indices for QUADLIST draws */
static unsigned g_quad_cap;

/* D3DVSDT: count in the high nibble, type in the low: 2 float, 0 D3DCOLOR (with count 4), 5 short,
 * 1 normalized short, 4 normalized byte, 6 NORMPACKED3 (0x16, unpacked in the shader), 0x72 FLOAT2H (not
 * handled). *special: 1 D3DCOLOR (swizzle), 2 NORMPACKED3 (unpack). */
static int gl_attr(uint32_t fmt, GLint *size, GLenum *type, GLboolean *norm, int *special)
{
    *special = 0;
    if (fmt == 0x72) return -1;
    if (fmt == 0x16) { *size = 2; *type = GL_UNSIGNED_SHORT; *norm = GL_FALSE; *special = 2; return 1; }
    uint32_t n = fmt >> 4, t = fmt & 0xF;
    if (!n) return 0;                                       /* NONE */
    switch (t) {
    case 2: *size = (GLint)n; *type = GL_FLOAT; *norm = GL_FALSE; return 1;
    case 0: *size = 4; *type = GL_UNSIGNED_BYTE; *norm = GL_TRUE; *special = 1; return 1;
    case 5: *size = (GLint)n; *type = GL_SHORT; *norm = GL_FALSE; return 1;
    case 1: *size = (GLint)n; *type = GL_SHORT; *norm = GL_TRUE; return 1;
    case 4: *size = (GLint)n; *type = GL_UNSIGNED_BYTE; *norm = GL_TRUE; return 1;
    default: return -1;
    }
}

/* Attributes of the current program from the vertex attribute format (SelectVertexShaderDirect), with the
 * streams' buffers pointed at guest RAM from vertex `first` on. Returns the D3DCOLOR mask, or -1. */
/* Streams whose stride is not a multiple of 4 (DPL's cars: 26-byte vertices with two short positions,
 * damage morphing) put every other vertex's 16-bit inputs off 4-byte alignment, and GXM fetched those
 * wrong - stretched spikes and stray triangles. Those streams are converted on the CPU to aligned float4
 * attributes, the way the prototype port fed all its vertices, into a ring of GPU memory in three parts
 * (the GPU draws a frame or two behind: a part is reused two frames after it was filled). */
#define REPACK_PART (4u << 20)
#define REPACK_PARTS 5u                 /* a part is reused 5 frames on: the GPU and the render thread are up to 3 behind */
static int g_float4_all = 1;            /* DPL_VTX_DIRECT=1: only the misaligned streams are converted */
static uint32_t g_vmin;                 /* the draw's lowest vertex used (xd3d_r_draw): conversion starts there */
/* Deferred inputs (resolve_inputs): the vertex cache, conversions and index ranges on the render thread, not the
 * game's (DPL_DEFER=0 at launch / rtrig.txt defer=0: on the game's thread as before). The vertex cache is then
 * the render thread's alone; its allocations take plain gpu_alloc (gpu_alloc_short would walk the game thread's
 * texture cache). g_defer_inputs: defined with the other switches, at the top. */
static uint8_t *g_repack;
static uint32_t g_repack_used, g_repack_frame = ~0u;
static GLuint g_vbo_attr[16];
static float *repack_alloc(uint32_t bytes)
{
    if (!g_repack && !(g_repack = (uint8_t *)gpu_alloc(REPACK_PARTS * REPACK_PART))) return NULL;
    if (g_repack_frame != g_frame) { g_repack_frame = g_frame; g_repack_used = 0; }
    bytes = (bytes + 127u) & ~127u;
    if (g_repack_used + bytes > REPACK_PART) { RONCE("vertex repack ring full (%u KB a frame)\n", REPACK_PART >> 10); return NULL; }
    float *p = (float *)(g_repack + (g_frame % REPACK_PARTS) * REPACK_PART + g_repack_used);
    g_repack_used += bytes;
    return p;
}
static int16_t rd16(const uint8_t *p) { int16_t v; memcpy(&v, p, 2); return v; }
static float rdf(const uint8_t *p) { float v; memcpy(&v, p, 4); return v; }
/* n vertices of one input (D3DVSDT format `fmt`) to float4, as the NV2A presents them (missing y z = 0,
 * w = 1; D3DCOLOR as RGBA; NORMPACKED3 unpacked) */
static void repack_attr(uint32_t fmt, const uint8_t *src, uint32_t stride, uint32_t n, float *dst)
{
    uint32_t cnt = fmt >> 4, t = fmt & 0xF;
    for (uint32_t i = 0; i < n; ++i, src += stride, dst += 4) {
        float v[4] = { 0, 0, 0, 1 };
        if (fmt == 0x16) {
            uint32_t w; memcpy(&w, src, 4);
            int x = (int)(w & 0x7FF), y = (int)((w >> 11) & 0x7FF), z = (int)(w >> 22);
            if (x >= 1024) x -= 2048;
            if (y >= 1024) y -= 2048;
            if (z >= 512) z -= 1024;
            v[0] = x / 1023.0f; v[1] = y / 1023.0f; v[2] = z / 511.0f;
        } else if (t == 0) {                               /* D3DCOLOR: B G R A in memory */
            v[0] = src[2] / 255.0f; v[1] = src[1] / 255.0f; v[2] = src[0] / 255.0f; v[3] = src[3] / 255.0f;
        } else {
            for (uint32_t k = 0; k < cnt && k < 4; ++k)
                v[k] = t == 2 ? rdf(src + 4 * k) : t == 5 ? (float)rd16(src + 2 * k) : t == 1 ? rd16(src + 2 * k) / 32767.0f
                     : t == 4 ? src[k] / 255.0f : 0.0f;
        }
        memcpy(dst, v, sizeof v);
    }
}

/* Converted inputs of vertex buffers kept between frames: the city's and the cars' vertices don't change
 * (the cars are posed in the vertex program), and converting all of them every frame cost ~80 ms a mission
 * frame. Keyed by the input's guest address, format, stride and vertex count; a fingerprint of the
 * stream's bytes is checked every 16 frames (as with textures) and the copy made again when it changed.
 * User-pointer draws (their data is rewritten every call) always go through the per-frame ring. */
typedef struct { uint32_t addr, fmt, stride, n, hash, checked, used, stable, full, sample; float *buf; } vc_ent;
/* Adaptive checking (DPL_VC_ADAPT=0 / rtrig.txt vcadapt=0: every frame in full). A stream unchanged for 16
 * checks is then only sampled (vc_sample: 16 x 16 bytes, its ends included) and hashed in full every 8th
 * frame: the city's static geometry was hashed in full every frame, 1.5-2.7 MB at ~130 MB/s (cold memory),
 * 10-20 ms a frame. A rewritten buffer (the city streams geometry into reused ones) changes the samples;
 * an edit the samples miss shows within 8 frames. Streams that change go back to full checks at once. */
static int g_vc_adapt = -1, g_vc_adapt_default = 1, g_memlog;
/* gxm15 (the coordinator, 10-29: "vertex streams hashed ~274 KB in ~4 ms", ~70-110 MB/s): the streams are cold guest
 * memory (the city's static geometry, hundreds of KB a frame, never in the 1 MB L2 between checks), and the hashes
 * read them a cache line after another - each miss waited for before the next was asked for. With dpl_vc_hash_pf on,
 * the lines are asked for ahead (PLD): vc_hash 512 bytes ahead of its loop, vc_sample all 16 of its lines before it
 * reads any, tex_hash's sampled path 8 samples ahead. The same bytes in the same order: the same hashes, so the
 * switch can flip on any frame. 0: the loops as before. rtrig vchashpf=. The 5 s line: "vertex streams hashed ..."
 * (with the calls and MB/s) and "sampled ... (1 in 8 timed)". */
int dpl_vc_hash_pf = 1;
static uint64_t g_vs_us, g_vs_n, g_vh_n;      /* vc_sample: time (1 in 8 timed, x8) and calls; vc_hash calls */
static uint32_t vc_sample(const uint8_t *p, uint32_t n)
{
    uint32_t h = 0x811C9DC5u ^ n, w[4];
    if (n < 256) { rc_count(1, p, n, ~0u); for (uint32_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x01000193u; return h; }
    rc_count(1, p, n, 16u);                           /* gxm19 */
    const int tim = (g_vs_n++ & 7u) == 0u && dpl_gxm_prof;   /* gxm63 (D): the clock pair only with the profiler on (the count stays) */
    const uint64_t t0 = tim ? sceKernelGetProcessTimeWide() : 0u;
    if (dpl_vc_hash_pf)                               /* every sample's line asked for first: the misses overlap */
        for (uint32_t k = 0; k < 16; ++k) __builtin_prefetch(p + (k == 15 ? n - 16 : (uint32_t)(((uint64_t)(n - 16) * k) / 15) & ~3u));
    for (uint32_t k = 0; k < 16; ++k) {
        uint32_t at = k == 15 ? n - 16 : (uint32_t)(((uint64_t)(n - 16) * k) / 15) & ~3u;
        memcpy(w, p + at, 16);
        h = (h ^ w[0]) * 0x01000193u; h = (h ^ w[1]) * 0x01000193u; h = (h ^ w[2]) * 0x01000193u; h = (h ^ w[3]) * 0x01000193u;
    }
    if (tim) g_vs_us += (sceKernelGetProcessTimeWide() - t0) * 8u;
    return h;
}
/* Whole-buffer fingerprint up to 64 KB (the loading screen's text and the HUD are rewritten in place every
 * frame, a few vertices at a time: sampling missed them and showed last frame's letters); the big static
 * city chunks take the sampled one. */
/* Four FNV lanes over 16-byte steps: one serial multiply chain ran at about a byte a cycle, and every
 * stream in view is hashed each frame (vcache_get). */
static uint64_t g_vh_bytes, g_vh_us, g_rp_us;   /* bytes hashed / time hashing / time converting, per stats period */
static uint32_t vc_hash(const uint8_t *p, uint32_t n)
{
    if (n > 65536) { rc_count(0, p, n, 512u); return tex_hash(p, n); }   /* gxm19: pages read */
    rc_count(0, p, n, ~0u);
    const uint64_t t0 = dpl_gxm_prof ? sceKernelGetProcessTimeWide() : 0u;   /* gxm63 (D): timed only with the profiler on */
    uint32_t h0 = 0x811C9DC5u ^ n, h1 = 0x050C5D1Fu ^ n, h2 = 0x1B873593u ^ n, h3 = 0x2C1B3C6Du ^ n, w[4], i = 0;
    if (dpl_vc_hash_pf) {                             /* gxm15: the same lanes, 16 lines (512 bytes) asked for ahead */
        for (uint32_t a = 0; a < 512u && a < n; a += 32u) __builtin_prefetch(p + a);
        for (; i + 32 <= n; i += 32) {
            __builtin_prefetch(p + i + 512u);         /* a hint: past the end it loads nothing and faults nothing */
            memcpy(w, p + i, 16);
            h0 = (h0 ^ w[0]) * 0x01000193u; h1 = (h1 ^ w[1]) * 0x01000193u;
            h2 = (h2 ^ w[2]) * 0x01000193u; h3 = (h3 ^ w[3]) * 0x01000193u;
            memcpy(w, p + i + 16, 16);
            h0 = (h0 ^ w[0]) * 0x01000193u; h1 = (h1 ^ w[1]) * 0x01000193u;
            h2 = (h2 ^ w[2]) * 0x01000193u; h3 = (h3 ^ w[3]) * 0x01000193u;
        }
    }
    for (; i + 16 <= n; i += 16) {
        memcpy(w, p + i, 16);
        h0 = (h0 ^ w[0]) * 0x01000193u; h1 = (h1 ^ w[1]) * 0x01000193u;
        h2 = (h2 ^ w[2]) * 0x01000193u; h3 = (h3 ^ w[3]) * 0x01000193u;
    }
    for (; i < n; ++i) h0 = (h0 ^ p[i]) * 0x01000193u;
    g_vh_bytes += n; g_vh_n++;
    if (t0) g_vh_us += sceKernelGetProcessTimeWide() - t0;   /* gxm63 */
    return h0 ^ (h1 * 3u) ^ (h2 * 5u) ^ (h3 * 7u);
}
#define VC_SIZE 8192
static vc_ent g_vc[VC_SIZE];
static unsigned g_vc_made, g_vc_kb;
static int g_vc_inplace;                   /* rtrig.txt vcinplace=1: a changed stream reconverted into its old buffer */
static unsigned g_vc_renewed;              /* changed streams given a new buffer since the last stats line */
/* `stream` = the guest bytes of the draw's first vertex, `offset` = the input's offset in a vertex; the
 * returned buffer holds the input converted, n float4s. `memo`: the stream's hash and sample for this draw,
 * shared by its inputs (memo[0] set once memo[1] holds the hash, memo[2] once memo[3] holds the sample) -
 * each input used to hash, then to sample, the whole stream again: 16 cold cache lines an input, ~4 inputs a
 * stream, a thousand draws: ~10 of the 18 ms a city frame spent setting up inputs. */
static float *vcache_get(uint32_t addr, uint32_t fmt, uint32_t stride, uint32_t n, const uint8_t *stream, uint32_t offset, uint32_t *memo,
                         uint32_t now)   /* gxm71: the calling side's frame (the render thread's rt_frame, the recording side's g_frame) */
{
#define VC_STREAM_HASH() (memo[0] ? memo[1] : (memo[0] = 1, memo[1] = vc_hash(stream, n * stride)))
#define VC_STREAM_SAMPLE() (memo[2] ? memo[3] : (memo[2] = 1, memo[3] = vc_sample(stream, n * stride)))
    unsigned home = (addr * 2654435761u ^ fmt * 40503u ^ n * 97u ^ stride) % VC_SIZE;
    vc_ent *e = NULL, *victim = NULL;
    for (unsigned k = 0; k < 8; ++k) {
        vc_ent *c = &g_vc[(home + k) % VC_SIZE];
        if (c->buf && c->addr == addr && c->fmt == fmt && c->stride == stride && c->n == n) { e = c; break; }
        if (!victim || !c->buf || (victim->buf && c->used < victim->used)) victim = c;
    }
    if (e) {
        e->used = now;
        if (e->checked == now) { g_vc_fast++; return e->buf; }   /* once a frame: the city streams geometry into reused buffers */
        e->checked = now;
        if (g_vc_adapt < 0) { const char *ev = getenv("DPL_VC_ADAPT"); g_vc_adapt = g_vc_adapt_default = !(ev && !atoi(ev)); }
        if (g_vc_adapt && e->stable >= 16 && now - e->full < 8 && VC_STREAM_SAMPLE() == e->sample)
            { g_vc_sampled++; return e->buf; }          /* settled, and the samples agree */
        if (e->stable == 15) (void)VC_STREAM_SAMPLE();   /* gxm71 (F3): the samples before the hash (the memo keeps them) */
        uint32_t h = VC_STREAM_HASH();
        e->full = now;
        if (h == e->hash) {
            if (e->stable < 16 && ++e->stable == 16) e->sample = VC_STREAM_SAMPLE();
            g_vc_full++;
            return e->buf;
        }
        e->stable = 0;
        g_vc_changed++; g_vc_conv_bytes += n * 16u;
        /* changed in place in guest memory: converted again, into a new buffer. The old one may still be read:
         * the render thread and the GPU draw the frame before this one from it (the game's thread records the
         * next frame meanwhile), and rewriting it under them drew that frame with half-new vertices - huge
         * triangles in flat colours, different every frame, in the busy parts of the city. g_vc_inplace=1
         * (rtrig.txt vcinplace=1) goes back to rewriting it. */
        float *nb = g_vc_inplace ? NULL : (float *)gpu_alloc(n * 16u);
        if (nb) { gpu_free_later(e->buf); e->buf = nb; g_vc_renewed++; }
        uint64_t t0 = sceKernelGetProcessTimeWide();
        repack_attr(fmt, stream + offset, stride, n, e->buf);
        g_rp_us += sceKernelGetProcessTimeWide() - t0;
        e->hash = h;
        return e->buf;
    }
    if (victim->buf) { gpu_free_later(victim->buf); victim->buf = NULL; }
    float *buf = (float *)gpu_alloc(n * 16u);
    if (!buf) {                                      /* short of GPU memory: the conversions unused for 60 frames go */
        unsigned freed = 0;
        for (unsigned k = 0; k < VC_SIZE; ++k)
            if (g_vc[k].buf && now - g_vc[k].used > 60) { gpu_free_later(g_vc[k].buf); g_vc[k].buf = NULL; freed++; }
        RLOG("vertex cache: GPU memory short, %u conversions released\n", freed);
        if (!(buf = (float *)gpu_alloc(n * 16u))) return NULL;
    }
    (void)VC_STREAM_HASH();                          /* gxm71 (F3): hashed before the conversion (the memo keeps it) */
    uint64_t t0 = sceKernelGetProcessTimeWide();
    repack_attr(fmt, stream + offset, stride, n, buf);
    g_rp_us += sceKernelGetProcessTimeWide() - t0;
    g_vc_new++; g_vc_conv_bytes += n * 16u;
    victim->addr = addr; victim->fmt = fmt; victim->stride = stride; victim->n = n; victim->buf = buf;
    victim->hash = VC_STREAM_HASH(); victim->checked = victim->used = victim->full = now; victim->stable = 0;
    g_vc_made++; g_vc_kb += (n * 16u) >> 10;
    return buf;
#undef VC_STREAM_HASH
#undef VC_STREAM_SAMPLE
}

/* the record's next input, cleared (xd3d_r_draw leaves the 16 slots as they were: only nattr of them are used) */
static inline rattr_t *attr_new(rdraw_t *rec) { rattr_t *at = &rec->attr[rec->nattr++]; memset(at, 0, sizeof *at); return at; }
static int setup_attributes(const dpl_vs_source *vs, uint32_t first, uint32_t count, uint32_t *bgra_out, uint32_t *odd_out, rdraw_t *rec)
{
    int bind = rec != NULL;                       /* with a record: the inputs' buffers are made and recorded */
    uint32_t vaf = xd3d_state.vaf, bgra = 0, odd = 0;
    uint32_t memo[4][4] = {{0}};                  /* per stream: its hash and sample for this draw (vcache_get) */
    if (!vaf) { RONCE("draw without a vertex attribute format (declaration/FVF path not handled yet)\n"); return -1; }
    const float (*cur)[4] = xd3d_current_attributes();
    const uint8_t *vh = dpl_rec_fast ? (const uint8_t *)guest_span(vaf, 256) : NULL;   /* gxm/recside.inc: one lookup */
    for (int r = 0; r < 16; ++r) {
        if (!(vs->inputs & (1u << r))) continue;
        uint32_t stream, offset, fmt;
        if (vh) { memcpy(&stream, vh + r * 16, 4); memcpy(&offset, vh + r * 16 + 4, 4); memcpy(&fmt, vh + r * 16 + 8, 4); }
        else { uint32_t e = vaf + (uint32_t)r * 16u; stream = X_M32(e); offset = X_M32(e + 4); fmt = X_M32(e + 8); }
        GLint size; GLenum type; GLboolean norm; int is_bgra;
        int k = gl_attr(fmt, &size, &type, &norm, &is_bgra);
        if (k < 0) { RLOG("vertex format %02X (v%d) not handled\n", fmt, r); return -1; }
        if (k == 0 || stream >= 4 || !xd3d_state.stream_vb[stream]) {         /* persistent register value */
            if (bind) {
                rattr_t *at = attr_new(rec);
                at->kind = 1; at->r = (uint8_t)r;
                static const float dflt[4] = { 0, 0, 0, 1 };
                memcpy(at->v, cur ? cur[r] : dflt, sizeof at->v);
            }
            continue;
        }
        if (g_float4_all || (xd3d_state.stream_stride[stream] & 3u)) {   /* converted on the CPU (above): plain float4 */
            if (!bind) continue;
            uint32_t stride = xd3d_state.stream_stride[stream], vmin = g_vmin < count ? g_vmin : 0, n = count > vmin ? count - vmin : 1;
            uint32_t data = X_M32(xd3d_state.stream_vb[stream] + 4);
            if (rec->defer) {                       /* made on the render thread (resolve_inputs) */
                rattr_t *at = attr_new(rec);
                at->kind = 4; at->r = (uint8_t)r; at->vbo = g_vbo_attr[r];
                at->gaddr = 0x80000000u | data; at->stride = (GLsizei)stride; at->offset = offset; at->gfmt = fmt;
                at->stream = (uint8_t)stream;
                continue;
            }
            uint32_t a = (xd3d_state.up_draw ? data : (0x80000000u | data)) + (first + vmin) * stride;
            const uint8_t *host = (const uint8_t *)guest_span(a, n * stride);
            float *dst = !host ? NULL : xd3d_state.up_draw ? NULL : vcache_get(a + offset, fmt, stride, n, host, offset, memo[stream], g_frame);
            if (!dst && host && (dst = repack_alloc(n * 16u))) repack_attr(fmt, host + offset, stride, n, dst);
            if (!dst) { RONCE("stream %u at %08X: no repack\n", stream, a); return -1; }

            rattr_t *at = attr_new(rec);
            at->kind = 2; at->r = (uint8_t)r; at->vbo = g_vbo_attr[r];
            at->ptr = (uint8_t *)dst - vmin * 16u;   /* indices still count from `first` */
            at->offset = vmin; at->size = (GLint)n;  /* the converted range (garbcheck) */
            { static unsigned nlog; if (nlog++ < 4) RLOG("v%d: %u vertices of stride %u converted to float4\n", r, n, stride); }
            continue;
        }
        if (is_bgra == 1) bgra |= 1u << r;
        if (is_bgra == 2) bgra |= 0x10000u << r;
        /* two shorts at an odd offset (DPL's texture coordinates at +9): GXM misreads 16-bit attributes that
         * are not 2-byte aligned - the prototype, which fed every attribute as float4, never met it. Fed as
         * four bytes, rebuilt in the vertex program (xv_s16x2). */
        if (type == GL_SHORT && (offset & 1)) {
            if (size == 2) { odd |= 1u << r; size = 4; type = GL_UNSIGNED_BYTE; if (norm) odd |= 0x10000u << r; norm = GL_FALSE; }
            else RONCE("vertex input v%d: %d shorts at odd offset %u (only pairs are rebuilt)\n", r, (int)size, offset);
        }
        if (!bind) continue;
        uint32_t stride = xd3d_state.stream_stride[stream];
        uint32_t data = X_M32(xd3d_state.stream_vb[stream] + 4);
        uint32_t a = (xd3d_state.up_draw ? data : (0x80000000u | data)) + first * stride;
        void *host = guest_span(a, (count ? count : 1) * (stride ? stride : 16));
        if (!host) { RLOG("stream %u at %08X not contiguous\n", stream, a); return -1; }
        rattr_t *at = attr_new(rec);       /* the guest's stream itself (DPL_VTX_DIRECT=1 only) */
        at->kind = 3; at->r = (uint8_t)r; at->vbo = g_vbo[stream]; at->ptr = host;
        at->size = size; at->type = type; at->norm = norm; at->stride = (GLsizei)stride; at->offset = offset;
    }
    *bgra_out = bgra;
    if (odd_out) *odd_out = odd;
    return 0;
}

/* DEFER USER-POINTER DRAWS (r241, the menu's DEBUG page): a user-pointer draw's vertices copied into its record so the
 * render thread makes its inputs (xd3d_r_draw, resolve_inputs). Only when every input the program reads from a stream
 * reads stream 0 (the user pointer). The range is what setup_attributes would convert: the indices' [lo, top] from the
 * index base, or `count` vertices from the start vertex. Returns the guest bytes to copy (first vertex, bytes), or
 * NULL for the old path (converted on this thread). */
/* gxm/recside.inc (dpl_rec_late): the recording thread's part - what setup_attributes would read now (the streams'
 * Data words and strides, the current attribute registers), not the VAF entries */
static void rec_late_capture(const dpl_vs_source *vs, rdraw_t *d)
{
    d->late = dpl_rec_late == 2 ? 2 : 1;
    d->l_vaf = xd3d_state.vaf;
    d->l_inputs = (uint16_t)vs->inputs;
    for (unsigned st = 0; st < 4; ++st) {
        const uint32_t vb = xd3d_state.stream_vb[st];
        if (vb) { d->l_sbound |= (uint8_t)(1u << st); d->l_sdata[st] = X_M32(vb + 4); }
        d->l_stride[st] = xd3d_state.stream_stride[st];
    }
    const float (*cur)[4] = xd3d_current_attributes();
    static const float dflt[4] = { 0, 0, 0, 1 };
    for (unsigned r = 0; r < 16; ++r) if (vs->inputs & (1u << r)) memcpy(d->l_cur[r], cur ? cur[r] : dflt, sizeof d->l_cur[r]);
    g_rec_late++;
}
/* The render thread's part: the attribute records setup_attributes makes for a deferred float4 draw (kind 1 for a
 * register, kind 4 for a stream), from the VAF entries read now and the record's capture, into out[] (*n of them).
 * 0: a format not handled (the draw is dropped, as setup_attributes' failure dropped it). */
static int late_build(const rdraw_t *d, rattr_t *out, uint8_t *n)
{
    *n = 0;
    const uint32_t vaf = d->l_vaf;
    const uint8_t *vh = (const uint8_t *)guest_span(vaf, 256);
    for (int r = 0; r < 16; ++r) {
        if (!(d->l_inputs & (1u << r))) continue;
        uint32_t stream, offset, fmt;
        if (vh) { memcpy(&stream, vh + r * 16, 4); memcpy(&offset, vh + r * 16 + 4, 4); memcpy(&fmt, vh + r * 16 + 8, 4); }
        else { uint32_t e = vaf + (uint32_t)r * 16u; stream = X_M32(e); offset = X_M32(e + 4); fmt = X_M32(e + 8); }
        GLint size; GLenum type; GLboolean norm; int is_bgra;
        const int k = gl_attr(fmt, &size, &type, &norm, &is_bgra);
        if (k < 0) {
            if (g_rec_late_bad++ < 8) RLOG("render thread: vertex format %02X (v%d) not handled: draw dropped\n", fmt, r);
            return 0;
        }
        rattr_t *at = &out[(*n)++];
        memset(at, 0, sizeof *at);                        /* as attr_new */
        at->r = (uint8_t)r;
        if (k == 0 || stream >= 4 || !(d->l_sbound & (1u << stream))) {   /* a persistent register value */
            at->kind = 1;
            memcpy(at->v, d->l_cur[r], sizeof at->v);
            continue;
        }
        at->kind = 4; at->vbo = g_vbo_attr[r];               /* made by resolve_inputs, as a recorded kind 4 */
        at->gaddr = 0x80000000u | d->l_sdata[stream]; at->stride = (GLsizei)d->l_stride[stream]; at->offset = offset; at->gfmt = fmt;
        at->stream = (uint8_t)stream;
    }
    return 1;
}
static int late_attributes(rdraw_t *d) { return late_build(d, d->attr, &d->nattr); }
/* dpl_rec_late = 2: the record carries setup_attributes' records too; the late ones are built aside and compared,
 * field by field (kind, register, and a register value or a stream's vbo, base, stride, offset, format, stream) */
static void late_verify(const rdraw_t *d)
{
    rattr_t tmp[16];
    uint8_t n = 0;
    const int ok = late_build(d, tmp, &n);
    int bad = !ok || n != d->nattr;
    for (unsigned i = 0; !bad && i < n; ++i) {
        const rattr_t *a = &d->attr[i], *b = &tmp[i];
        if (a->kind != b->kind || a->r != b->r) bad = 1;
        else if (a->kind == 1) bad = memcmp(a->v, b->v, sizeof a->v) != 0;
        else bad = a->vbo != b->vbo || a->gaddr != b->gaddr || a->stride != b->stride || a->offset != b->offset
                   || a->gfmt != b->gfmt || a->stream != b->stream;
    }
    g_rec_late_checked++;
    if (!bad) return;
    if (g_rec_late_mism++ < 8) {
        RLOG("[fail] late inputs differ (vs %08X, vaf %08X): recorded %u, late %u%s\n", d->vsva, d->l_vaf, d->nattr, n, ok ? "" : " (late: a format not handled)");
        for (unsigned i = 0; i < 16 && (i < d->nattr || i < n); ++i) {
            const rattr_t *a = i < d->nattr ? &d->attr[i] : NULL, *b = i < n ? &tmp[i] : NULL;
            RLOG("[fail]   %u: recorded kind %d v%d base %08X stride %d off %u fmt %02X s%d | late kind %d v%d base %08X stride %d off %u fmt %02X s%d\n", i,
                 a ? a->kind : -1, a ? a->r : -1, a ? a->gaddr : 0u, a ? (int)a->stride : 0, a ? a->offset : 0u, a ? a->gfmt : 0u, a ? a->stream : -1,
                 b ? b->kind : -1, b ? b->r : -1, b ? b->gaddr : 0u, b ? (int)b->stride : 0, b ? b->offset : 0u, b ? b->gfmt : 0u, b ? b->stream : -1);
        }
    }
}

int dpl_up_defer = 1;
static uint32_t g_up_def_draws;
static uint64_t g_up_def_bytes;
static const uint8_t *up_draw_range(const dpl_vs_source *vs, int indexed, uint32_t count, uint32_t data,
                                    uint32_t *first_out, uint32_t *bytes_out)
{
    const uint32_t vaf = xd3d_state.vaf, stride = xd3d_state.stream_stride[0], vb = xd3d_state.stream_vb[0];
    if (!vaf || !vb || !stride || !count) return NULL;
    for (int r = 0; r < 16; ++r) {
        if (!(vs->inputs & (1u << r))) continue;
        const uint32_t e = vaf + (uint32_t)r * 16u, stream = X_M32(e), fmt = X_M32(e + 8);
        GLint size; GLenum type; GLboolean norm; int is_bgra;
        const int k = gl_attr(fmt, &size, &type, &norm, &is_bgra);
        if (k == 0 || stream >= 4 || !xd3d_state.stream_vb[stream]) continue;   /* a register value */
        if (k < 0 || stream != 0) return NULL;
    }
    uint32_t base = data, lo = 0, hi = count;     /* unindexed: `data` is the start vertex */
    if (indexed) {
        const uint16_t *ix = (const uint16_t *)guest_span(data, count * 2u);
        if (!ix) return NULL;
        uint16_t top = 0, mn = 0xFFFF;
        for (uint32_t i = 0; i < count; ++i) { if (ix[i] > top) top = ix[i]; if (ix[i] < mn) mn = ix[i]; }
        base = xd3d_state.index_base; lo = mn; hi = (uint32_t)top + 1u;
    }
    const uint32_t bytes = (hi - lo) * stride;
    if (!bytes || bytes > (256u << 10)) return NULL;   /* a big one: the old path */
    const uint8_t *p = (const uint8_t *)guest_span(X_M32(vb + 4) + (base + lo) * stride, bytes);
    if (!p) return NULL;
    *first_out = base + lo; *bytes_out = bytes;
    return p;
}

static GLenum gl_prim(uint32_t prim, uint32_t *count)
{
    switch (prim) {
    case 1: return GL_POINTS;
    case 2: return GL_LINES;
    case 3: case 4: return GL_LINE_STRIP;
    case 5: return GL_TRIANGLES;
    case 6: case 9: return GL_TRIANGLE_STRIP;      /* QUADSTRIP: the same vertex order */
    case 7: case 10: return GL_TRIANGLE_FAN;       /* POLYGON */
    case 8: *count = *count / 4 * 6; return GL_TRIANGLES;   /* QUADLIST, rewritten */
    default: return 0;
    }
}

static void quad_indices(uint16_t *out, const uint16_t *src, uint32_t quads)
{
    for (uint32_t q = 0; q < quads; ++q) {
        uint16_t a = src ? src[4 * q] : (uint16_t)(4 * q), b = src ? src[4 * q + 1] : (uint16_t)(4 * q + 1);
        uint16_t c = src ? src[4 * q + 2] : (uint16_t)(4 * q + 2), d = src ? src[4 * q + 3] : (uint16_t)(4 * q + 3);
        uint16_t *o = out + 6 * q;
        o[0] = a; o[1] = b; o[2] = c; o[3] = a; o[4] = c; o[5] = d;
    }
}

/* ---- the hooks ------------------------------------------------------------------------------------ */

static int target_is_backbuffer(void) { return !xd3d_offscreen_rt; }

static uint32_t g_rt, g_rt_back;          /* the colour target (surface header) the game set, the back buffer */

void xd3d_r_state(const char *what, uint32_t a, uint32_t b, uint32_t v)
{
    if (!strcmp(what, "SetRenderTarget")) {
        if (__builtin_expect(dpl_rain_live, 0) && a && a != v) rain_emit();   /* gxm97: the city is done, the game goes to another target */
        if (a) g_rt = a;
        g_rt_back = v;
        static uint32_t seen[16]; static unsigned ns;   /* the targets the game draws to, once each */
        unsigned i;
        for (i = 0; i < ns; ++i) if (seen[i] == a) break;
        if (a && i == ns && ns < 16) {
            seen[ns++] = a;
            uint32_t f = X_M32(a + 12), sz = X_M32(a + 16);
            RLOG("render target %08X%s: data %08X format %08X (fmt %02X) size %08X (%ux%u), depth %08X\n", a, a == v ? " (back buffer)" : "",
                 X_M32(a + 4), f, X_FMT_FORMAT(f), sz, (sz & 0xFFF) + 1, ((sz >> 12) & 0xFFF) + 1, b);
        }
    }
}

/* gxm31 SPEED BLUR + GLOW: REAL (above, at glr_find): the game thread's side. glr_enter, at a draw or clear into an
 * offscreen target: 1 = it goes to a target of ours (the records switched to it first), 0 = skipped as before.
 * glr_leave: the records back to the game frame (a back-buffer draw or clear, the present). */
static void exec_target(uint8_t *pl);
static int glr_enter(void)
{
    if (!dpl_glow_real || !g_rt) return 0;
    if (!g_fbo_on || !xgl_fbo_force_ds) {         /* gxm31b: refused, said once */
        g_glr_refused++;
        RONCE("[fail] SPEED BLUR + GLOW REAL: %s - its targets stay undrawn (skipped as with OFF)\n",
              !g_fbo_on ? "no game-frame target (DPL_FBO=0)" : "no xgl (xgl_fbo_force_ds missing)");
        return 0;
    }
    if (!g_glr_rec && !(g_ox == 0 && g_oy == 0 && g_vw == g_tw && g_vh == g_th_rec)) { g_glr_refused++; return 0; }   /* the mapping: whole, proportional */
    const uint32_t f = X_M32(g_rt + 12), d = X_M32(g_rt + 4) & 0x03FFFFFFu;
    if (X_M32(g_rt + 16) || X_FMT_FORMAT(f) != 0x06u) { g_glr_refused++; return 0; }   /* swizzled A8R8G8B8 only (the chain's) */
    const int w = 1 << X_FMT_USIZE(f), h = 1 << X_FMT_VSIZE(f);
    if (w > 512 || h > 512) { g_glr_refused++; return 0; }
    if (dpl_glow_real == 1 && w < 256) return 0;   /* SPEED BLUR: the 256 targets only (the 128 ones stay undrawn) */
    unsigned e = glr_find(d, w, h, 0);
    if (!e) {
        if (g_glr_n >= GLR_MAX) { g_glr_refused++; RONCE("[fail] SPEED BLUR + GLOW REAL: a %dx%d surface %08X past the %u targets - not drawn\n", w, h, d, GLR_MAX); return 0; }
        e = ++g_glr_n;
        g_glr[e - 1].lo = d; g_glr[e - 1].hi = d + (uint32_t)(w * h * 4); g_glr[e - 1].w = w; g_glr[e - 1].h = h;
        RLOG("SPEED BLUR + GLOW REAL: target %u = surface %08X %dx%d (header %08X, frame %u)\n", e, d, w, h, g_rt, g_frame);
    }
    g_glr[e - 1].drawn = g_frame;
    if (e != g_glr_rec) {
        if (!g_glr_rec) {                     /* the game frame's mapping kept; a target is drawn 1:1 */
            g_glr_sv_sx = g_sx; g_glr_sv_sy = g_sy; g_glr_sv_ox = g_ox; g_glr_sv_oy = g_oy; g_glr_sv_vw = g_vw; g_glr_sv_vh = g_vh;
            g_sx = g_sy = 1.0f; g_ox = g_oy = 0;
            g_glr_splits++;
        }
        g_vw = w; g_vh = h;
        int32_t *k = (int32_t *)rq_begin(12);
        k[0] = (int32_t)e; k[1] = w; k[2] = h;
        rq_commit(exec_target);
        g_glr_rec = e;
    }
    g_glr_draws++;
    return 1;
}
static void glr_leave(void)
{
    if (!g_glr_rec) return;
    g_sx = g_glr_sv_sx; g_sy = g_glr_sv_sy; g_ox = g_glr_sv_ox; g_oy = g_glr_sv_oy; g_vw = g_glr_sv_vw; g_vh = g_glr_sv_vh;
    int32_t *k = (int32_t *)rq_begin(12);
    k[0] = 0; k[1] = k[2] = 0;
    rq_commit(exec_target);
    g_glr_rec = 0;
}
static uint32_t glr_bb_data(void) { return g_rt_back ? X_M32(g_rt_back + 4) & 0x03FFFFFFu : 0xFFFFFFFFu; }

/* the render thread's side: our targets (a colour texture and a framebuffer each, made at the first use), the one
 * bound (g_rt_cur, 0 the game frame) and the game frame's sizes while one is */
static struct { GLuint tex, fbo; } g_glr_rt[GLR_MAX];
static unsigned g_rt_cur;
static int g_rt_sv_th, g_rt_sv_rvw, g_rt_sv_rvh;
static unsigned g_glr_idle = 1000u;           /* frames since a target was bound: the game frame keeps its depth while < 2 */
static int g_glr_fbo_sampled;                 /* the game frame's texture was bound for a draw (present_frame resets its sampler) */
static void exec_target(uint8_t *pl)
{
    const int32_t *k = (const int32_t *)pl;
    const unsigned e = (unsigned)k[0];
    if (!e) {
        if (!g_rt_cur) return;
        glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
        g_th = g_rt_sv_th; g_rvw = g_rt_sv_rvw; g_rvh = g_rt_sv_rvh;
        g_rt_cur = 0;
        gs_invalidate();
        return;
    }
    if (e > GLR_MAX) return;
    if (!g_rt_cur) {
        g_rt_sv_th = g_th; g_rt_sv_rvw = g_rvw; g_rt_sv_rvh = g_rvh;
        if (xgl_fbo_force_ds) xgl_fbo_force_ds(g_fbo, 1);   /* from this frame's next game-frame scene (a first split loses this one's) */
    }
    if (!g_glr_rt[e - 1].fbo) {
        GLuint t = 0, fb = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, k[1], k[2], 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenFramebuffers(1, &fb);
        if (!t || !fb || !vglGetTexDataPointer(GL_TEXTURE_2D)) {
            RLOG("[fail] SPEED BLUR + GLOW REAL: target %u (%dx%d): texture %u framebuffer %u - SPEED BLUR + GLOW off\n", e, k[1], k[2], t, fb);
            dpl_glow_real = 0;                        /* this frame's draws into it land in the game frame; none after */
            if (fb) glDeleteFramebuffers(1, &fb);
            if (t) glDeleteTextures(1, &t);
            t = fb = 0;
        } else {
            glBindFramebuffer(GL_FRAMEBUFFER, fb);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
            sc_off();
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            glClear(GL_COLOR_BUFFER_BIT);             /* the chain adds into its targets: they start black */
            RLOG("SPEED BLUR + GLOW REAL: target %u made, %dx%d (texture %u at %p, framebuffer %u)\n", e, k[1], k[2], t,
                 vglGetTexDataPointer(GL_TEXTURE_2D), fb);
        }
        g_glr_rt[e - 1].tex = t; g_glr_rt[e - 1].fbo = fb;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, g_glr_rt[e - 1].fbo ? g_glr_rt[e - 1].fbo : g_fbo);
    g_th = k[2]; g_rvw = k[1]; g_rvh = k[2];
    g_rt_cur = e;
    g_glr_idle = 0;
    gs_invalidate();
}
/* bind_texture's: a stage substituted at the request (tex_request's rq_glr): our target's texture, or the game
 * frame's while a target is bound (else the fallback); the stage's sampler states as the request captured them */
static int glr_bind(unsigned stage, rtex_t *o, const rtex_t *rq)
{
    GLuint name = 0;
    if (rq->rq_glr == GLR_BB) { if (g_rt_cur) { name = g_fbo_tex; g_glr_fbo_sampled = 1; } }
    else if (rq->rq_glr <= GLR_MAX && g_glr_rt[rq->rq_glr - 1].fbo) name = g_glr_rt[rq->rq_glr - 1].tex;
    if (!name) return bind_fallback(stage, o);
    o->kind = 1; o->target = GL_TEXTURE_2D; o->name = name;
    o->ua = gxm_wrap(rq->rq_ts[0]); o->va = gxm_wrap(rq->rq_ts[1]);
    o->mag = rq->rq_ts[2] == 1 ? SCE_GXM_TEXTURE_FILTER_POINT : SCE_GXM_TEXTURE_FILTER_LINEAR;
    o->min = rq->rq_ts[3] == 1 ? SCE_GXM_TEXTURE_FILTER_POINT : SCE_GXM_TEXTURE_FILTER_LINEAR;
    o->mipf = 0;
    return 1;
}

/* One draw for DPL_RLOG / rtrig.txt rlog=: its state, textures, the first vertex's bytes, the combiner
 * constants, and - once per vertex program in a dump - the constants window it is given. */
static void log_draw(const dpl_vs_source *src, uint32_t def, int indexed, uint32_t prim, uint32_t count, uint32_t data,
                     uint32_t first, uint32_t bgra, const float *fogp, int cb, int cn)
{
    const xd3d_state_t *s = &xd3d_state;
    uint32_t at = xd3d_alpha_test();
    RLOG("draw%s prim %u n %u (%08X) vs %08X ps %08X bgra %04X rt %08X vp %u,%u %ux%u z%u w%u f%03X blend %u %03X %03X op %X cull %03X atest %u/%u/%02X fog %.0f %g..%g d%g col %08X mask %08X\n",
         indexed ? "Idx" : "", prim, count, data, src->va, def, bgra, g_rt, s->vp_x, s->vp_y, s->vp_w, s->vp_h, s->z_enable, s->z_write,
         s->z_func, s->alpha_blend, s->src_blend, s->dst_blend, s->blend_op, s->cull, (at >> 16) & 1, (at >> 8) & 7, at & 0xFF,
         (double)fogp[0], (double)fogp[1], (double)fogp[2], (double)fogp[3], s->fog_color, s->color_mask);
    {
        const xv_stencil *st = &s->stencil;
        if (st->enabled) RLOG("  stencil func %u ref %02X rmask %02X wmask %02X ops fail %u zfail %u pass %u\n",
                              st->func, st->ref, st->read_mask, st->write_mask, st->fail, st->depth_fail, st->pass);
    }
    for (unsigned t = 0; t < 4; ++t) {
        uint32_t h = s->texture[t];
        if (!h) continue;
        uint32_t f = X_M32(h + 12), sz = X_M32(h + 16);
        RLOG("  t%u hdr %08X data %08X fmt %02X%s %ux%u mips %u size %08X%s\n", t, h, X_M32(h + 4), X_FMT_FORMAT(f), (f & X_FMT_CUBEMAP) ? " cube" : "",
             1u << X_FMT_USIZE(f), 1u << X_FMT_VSIZE(f), X_FMT_MIPS(f), sz,
             (X_M32(h + 4) & 0x7FFFFFFFu) == (g_rt_back ? X_M32(g_rt_back + 4) & 0x7FFFFFFFu : 1) ? " = the back buffer" : "");
    }
    for (unsigned k = 0; k < 2; ++k) {
        const float *a = s->psc[k], *b = s->psc[8 + k];
        RLOG("  psc c0[%u] %.3f %.3f %.3f %.3f  c1[%u] %.3f %.3f %.3f %.3f\n", k, (double)a[0], (double)a[1], (double)a[2], (double)a[3],
             k, (double)b[0], (double)b[1], (double)b[2], (double)b[3]);
    }
    if (s->vaf) {                                          /* the vertex program's inputs: stream, offset, format */
        char line[240]; int k = 0;
        for (int r = 0; r < 16 && k < 220; ++r) {
            if (!(src->inputs & (1u << r))) continue;
            uint32_t e = s->vaf + (uint32_t)r * 16u;
            k += snprintf(line + k, sizeof line - k, " v%d:s%u+%u/%02X", r, X_M32(e), X_M32(e + 4), X_M32(e + 8));
        }
        RLOG("  inputs%s; strides %u %u %u %u\n", line, s->stream_stride[0], s->stream_stride[1], s->stream_stride[2], s->stream_stride[3]);
    }
    if (s->vaf && s->stream_vb[0]) {                       /* the first vertex of stream 0 */
        uint32_t stride = s->stream_stride[0], vd = X_M32(s->stream_vb[0] + 4);
        uint32_t a = (s->up_draw ? vd : (0x80000000u | vd)) + first * stride;
        char line[200]; int k = 0;
        for (uint32_t o = 0; o < stride && o < 48 && k < 180; o += 4) k += snprintf(line + k, sizeof line - k, " %08X", X_M32(a + o));
        RLOG("  v[%u] stride %u:%s\n", first, stride, line);
    }
    static uint32_t dumped[32]; static unsigned nd, dump_frame;
    if (dump_frame != g_frame) { dump_frame = g_frame; nd = 0; }
    unsigned i;
    for (i = 0; i < nd; ++i) if (dumped[i] == src->va) break;
    if (i == nd && nd < 32) {
        dumped[nd++] = src->va;
        for (int r = 0; r < cn; ++r) {
            const float *c = s->vsc[cb + r];
#if DPL_N14
            const xd3d_vtok_t *tk = xd3d_vsc_tok((unsigned)(cb + r));   /* gxm47 N14: a tagged row holds a sentinel */
            if (tk) { RLOG("  vs %08X c[%d] N14 token %u fpscr %08X\n", src->va, cb + r - 96, tk->ser, tk->fpscr); continue; }
#endif
            RLOG("  vs %08X c[%d] %g %g %g %g\n", src->va, cb + r - 96, (double)c[0], (double)c[1], (double)c[2], (double)c[3]);
        }
    }
}

/* rtrig.txt vram=: every texture copy is given back, so the next use makes it again in the pool now
 * preferred (gpu_alloc_tex) - an A/B of where the GPU fetches textures from, on the same frame. */
static void tex_drop_p8(void *unused)       /* rtrig palswap= (render thread: the texture cache is its own) */
{
    (void)unused;
    for (unsigned k = 0; k < TEX_HASH; ++k) if (X_FMT_FORMAT(g_tex[k].format) == 0x0B) g_tex[k].data = 0;
}
static void gpu_pool_switch(void);
static void gpu_pool_switch_rt(void *unused) { (void)unused; gpu_pool_switch(); }
static void gpu_pool_switch(void)
{
    unsigned nt = 0;
    for (unsigned i = 0; i < TEX_HASH; ++i)
        if (g_tex[i].copy) { gpu_free_later(g_tex[i].copy); g_tex[i].copy = NULL; g_tex[i].data = 0; nt++; }
    RLOG("texture copies now from %s: %u released\n", g_vram ? "CDRAM (then RAM)" : "RAM", nt);
}

/* ux0:data/DPLVita/rtrig.txt, read again whenever its size or time changes (checked every 2 s): "rlog=N"
 * logs the next N draws (log_draw), "psdbg=M" switches the fragment programs' debug output (ps_text). */
static void poll_trigger(void)
{
    static uint64_t last;
    static SceDateTime mtime;
    static SceOff fsize = -1;
    uint64_t now = sceKernelGetProcessTimeWide();
    if (now - last < 2000000) return;
    last = now;
    SceIoStat st;
    if (sceIoGetstat("ux0:data/DPLVita/rtrig.txt", &st) < 0) return;
    if (st.st_size == fsize && !memcmp(&st.st_mtime, &mtime, sizeof mtime)) return;
    fsize = st.st_size; mtime = st.st_mtime;
    char buf[256] = {0};
    SceUID fd = sceIoOpen("ux0:data/DPLVita/rtrig.txt", SCE_O_RDONLY, 0);
    if (fd < 0) return;
    sceIoRead(fd, buf, sizeof buf - 1);
    sceIoClose(fd);
    const char *p;
    if ((p = strstr(buf, "rlog="))) g_rlog = atoi(p + 5);
    if ((p = strstr(buf, "psdbg="))) g_psdbg = (uint32_t)atoi(p + 6);
    g_vsdbg = (p = strstr(buf, "vsdbg=")) ? (uint32_t)atoi(p + 6) : 0;
    g_skip_alpha_only = (p = strstr(buf, "skipa=")) ? atoi(p + 6) : 0;
    g_noz = (p = strstr(buf, "noz=")) ? atoi(p + 4) : 0;
    g_noclr = (p = strstr(buf, "noclr=")) ? atoi(p + 6) : 0;
    g_nodraw = (p = strstr(buf, "nodraw=")) ? atoi(p + 7) : 0;
    g_clrz = (p = strstr(buf, "clrz=")) ? atoi(p + 5) : 1;
    if ((p = strstr(buf, "palswap="))) {
        int v = atoi(p + 8) != 0;
        if (v != g_pal_abgr) { g_pal_abgr = v; rq_call(tex_drop_p8, NULL); }   /* the cache is the render thread's */
    }
    if ((p = strstr(buf, "clrlog="))) g_clrlog = atoi(p + 7);
    g_draw_lo = 0; g_draw_hi = ~0u;
    if ((p = strstr(buf, "drawrange="))) { char *q; g_draw_lo = (unsigned)strtoul(p + 10, &q, 10); g_draw_hi = *q == '-' ? (unsigned)strtoul(q + 1, NULL, 10) : ~0u; }
    g_nskipvs = 0;
    if ((p = strstr(buf, "skipvs="))) {
        const char *q = p + 7;
        while (g_nskipvs < 8) {
            char *e;
            uint32_t v = (uint32_t)strtoul(q, &e, 16);
            if (e == q) break;
            g_skipvs[g_nskipvs++] = v;
            if (*e != ',') break;
            q = e + 1;
        }
    }
    if ((p = strstr(buf, "census_k="))) {   /* gxm58 (B2 D1): censuses at FIXED DT advances (g_ck, xd3d_r_present) */
        unsigned n = 0; const char *q = p + 9;
        while (n < 8u) {
            char *e; const unsigned long v = strtoul(q, &e, 10);
            if (e == q) break;
            g_ck[n++] = (uint32_t)v;
            if (*e != ',') break;
            q = e + 1;
        }
        for (unsigned i = 1; i < n; ++i) for (unsigned j = i; j > 0 && g_ck[j - 1] > g_ck[j]; --j) { const uint32_t x = g_ck[j]; g_ck[j] = g_ck[j - 1]; g_ck[j - 1] = x; }
        g_ck_i = 0; __atomic_store_n(&g_ck_n, n, __ATOMIC_RELEASE);
        RLOG("census_k (gxm58): %u advances armed, first %u (FIXED DT %s)\n", n, n ? g_ck[0] : 0u, dpl_fixdt_hz ? "on" : "OFF: none will fire until it is on");
    }
    if (strstr(buf, "census=1")) {
        __atomic_store_n(&g_shot_req, strstr(buf, "shot=1") != NULL, __ATOMIC_RELAXED);
        __atomic_store_n(&g_census_req, 1, __ATOMIC_RELEASE);   /* gxm38: xd3d_r_present takes it (maybe the render thread) */
    }
    g_spool_every = (p = strstr(buf, "spool=")) ? atoi(p + 6) : 0;
    g_occl = (p = strstr(buf, "occl=")) ? atoi(p + 5) != 0 : -1;
    g_lodbudget = (p = strstr(buf, "lodbudget=")) ? atoi(p + 10) : -1;
    g_vpclip = (p = strstr(buf, "vpclip=")) ? atoi(p + 7) != 0 : g_vpclip_env;
    g_vsfix = (p = strstr(buf, "vsfix=")) ? atoi(p + 6) != 0 : g_vsfix_env;
    if (strstr(buf, "cubedump=1")) g_cubedump = 4;
    g_cubemode = (p = strstr(buf, "cubemode=")) ? atoi(p + 9) : 0;
    g_copycheck = (p = strstr(buf, "copycheck=")) ? atoi(p + 10) != 0 : 0;
    g_cubemip = (p = strstr(buf, "cubemip=")) ? atoi(p + 8) : 0;
    g_cubefs = (p = strstr(buf, "cubefs=")) ? (uint32_t)strtoul(p + 7, NULL, 0) : 0u;
    if ((p = strstr(buf, "texpeek="))) {     /* texpeek=<ps hex>,<stage>: the next 4 binds of that stage (exec_tex) */
        char *e = NULL;
        g_texpeek_ps = (uint32_t)strtoul(p + 8, &e, 16);
        g_texpeek_stage = e && *e == ',' ? (unsigned)atoi(e + 1) : 0u;
        g_texpeek_n = 4;
    }
    g_atv = (p = strstr(buf, "atv=")) ? (uint32_t)(atoi(p + 4) != 0) : 1;
    if (strstr(buf, "mem=1")) g_memlog = 1;
    if ((p = strstr(buf, "dump="))) mem_dump(p + 5);
    if (strstr(buf, "snapshot=1")) __atomic_store_n(&g_snapshot_req, 1, __ATOMIC_RELEASE);   /* taken on the game thread */
    {   /* tscale=s: the guest clock at s x real time (xk_thread.c), e.g. 0.1 to make a 3 fps frame look like 30 */
        extern void xk_set_time_scale(double s) __attribute__((weak));
        if (xk_set_time_scale) xk_set_time_scale((p = strstr(buf, "tscale=")) ? atof(p + 7) : 1.0);
    }
    g_vc_adapt = (p = strstr(buf, "vcadapt=")) ? atoi(p + 8) != 0 : g_vc_adapt_default;
    g_vc_inplace = (p = strstr(buf, "vcinplace=")) ? atoi(p + 10) != 0 : 0;
    {   extern int dpl_vc_stream;                  /* gxm/vcache2.inc: an entry a stream (1) or an input (0) */
        if ((p = strstr(buf, "vcstream="))) dpl_vc_stream = atoi(p + 9) != 0; }
    if ((p = strstr(buf, "pscdd="))) dpl_psc_dedup = atoi(p + 6) != 0;     /* gxm/recside.inc: combiner-block dedup */
    if ((p = strstr(buf, "recfast="))) dpl_rec_fast = atoi(p + 8) != 0;   /* gxm/recside.inc: the exact cuts */
    if ((p = strstr(buf, "vchashpf="))) dpl_vc_hash_pf = atoi(p + 9) != 0;   /* gxm15: the vertex hashes' prefetch */
    {   extern int dpl_vc_cdram, dpl_vc_short_quiet;                         /* gxm17: gxm/vcache2.inc */
        if ((p = strstr(buf, "vccdram="))) dpl_vc_cdram = atoi(p + 8) != 0;
        if ((p = strstr(buf, "vcquiet="))) dpl_vc_short_quiet = atoi(p + 8) != 0; }
    if ((p = strstr(buf, "projw="))) dpl_proj_written = atoi(p + 6) != 0;   /* gxm18: projective textures only where written */
    if ((p = strstr(buf, "glowreal="))) { int v_ = atoi(p + 9); dpl_glow_real = v_ < 0 ? 0 : v_ > 2 ? 2 : v_; }   /* gxm31 */
    {   extern int dpl_skip_undrawn;              /* gxm28 (defined with the census, below) */
        if ((p = strstr(buf, "skipundrawn="))) { int v_ = atoi(p + 12); dpl_skip_undrawn = v_ < 0 ? 0 : v_ > 2 ? 2 : v_; } }
    if ((p = strstr(buf, "merge="))) { int v_ = atoi(p + 6); dpl_draw_merge = v_ < 0 ? 0 : v_ > 4 ? 4 : v_; }   /* gxm/merge.inc: draw merging (2 = verify, 3 / 4 one class) */
    if ((p = strstr(buf, "reclate="))) { int v_ = atoi(p + 8); dpl_rec_late = v_ < 0 ? 0 : v_ > 2 ? 2 : v_; }   /* gxm/recside.inc: inputs on the render thread (2 = verify) */
    if ((p = strstr(buf, "reclidx="))) { int v_ = atoi(p + 8); dpl_rec_lidx = v_ < 0 ? 0 : v_ > 2 ? 2 : v_; }   /* gxm45 (gxm/recside.inc item 5): late indices (2 = verify) */
    if ((p = strstr(buf, "aelide="))) { extern int dpl_atest_elide; int v_ = atoi(p + 7); dpl_atest_elide = v_ < 0 ? 0 : v_ > 2 ? 2 : v_; }   /* gxm46: alpha-test elision (2 = count) */
    if ((p = strstr(buf, "rqwake="))) dpl_rq_wake_every = atoi(p + 7);   /* gxm/recside.inc: the render thread's wake batch */
    if ((p = strstr(buf, "gxmprof="))) dpl_gxm_prof = atoi(p + 8) != 0;   /* gxm/gxm_prof.inc: the render thread profiler + the record side's timers */
    {   /* rgmode=0..3: where the draw passes run (dpl_offload.c, as the menu's DRAW PASSES row: 0 game thread .. 3 own
         * core); here at the frame boundary on the game thread, where the menu applies it too. For A/B tests. */
        extern void dpl_offload_set_mode(int) __attribute__((weak));
        extern int dpl_offload_mode(void) __attribute__((weak));
        if ((p = strstr(buf, "rgmode=")) && dpl_offload_set_mode && dpl_offload_mode && atoi(p + 7) != dpl_offload_mode())
            dpl_offload_set_mode(atoi(p + 7));
    }
    g_defer_inputs = (p = strstr(buf, "defer=")) ? atoi(p + 6) != 0 : g_defer_env;
    { int w = (p = strstr(buf, "wclip=")) ? atoi(p + 6) : g_wclip_env; g_wclip = w >= 0 && w <= 2 ? w : 0; }
    g_zclip = (p = strstr(buf, "zclip=")) ? atoi(p + 6) != 0 : 1;
    if ((p = strstr(buf, "gxd="))) g_gxd = atoi(p + 4) != 0;   /* the direct GXM draw path (dpl_gxd.inc; the menu too) */
    if ((p = strstr(buf, "rscale="))) { int v = atoi(p + 7); g_rs_game = v < 0 ? 0 : v > 5 ? 5 : v; }   /* render scale in game (the menu too) */
    if ((p = strstr(buf, "rscalemenu="))) { int v = atoi(p + 11); g_rs_menu = v < 0 ? 0 : v > 3 ? 3 : v; }
    g_vstrim_off = (p = strstr(buf, "vstrim=")) ? atoi(p + 7) == 0 : 0;
    if ((p = strstr(buf, "fxhook="))) dpl_fxhook = atoi(p + 7) != 0;   /* only when given: the menu row keeps it otherwise */
    if ((p = strstr(buf, "vplog="))) g_vplog = atoi(p + 6);
    if (strstr(buf, "vtdump=1")) g_vtdump = 1;    /* served at the next 5 s stats line */
    /* (rowoff=, the view-bug switch, retired in r236: the bisect cleared all 22 suspect rows; the six src files are
     * built directly again) */
    {   /* lightinit=0: owned light components left as the original leaves them (decomp section 39), for an A/B */
        extern int dpl_light_init __attribute__((weak));
        if (&dpl_light_init) dpl_light_init = (p = strstr(buf, "lightinit=")) ? atoi(p + 10) != 0 : 1;
    }
    {   /* split=0 / split=1: the decomp's timed copies stop / start timing (tick, render views, vehicles, records).
         * Only when given: the menu's DECOMP TIMERS row (off at every boot) owns them otherwise (r373 - before, an
         * rtrig.txt without split= turned every timer on at frame 1 of every boot) */
        extern uint32_t dpl_tick_split __attribute__((weak)), dpl_render_split __attribute__((weak)),
                        dpl_veh_split __attribute__((weak)), dpl_rec_split __attribute__((weak)), dpl_mat_split __attribute__((weak));
        if ((p = strstr(buf, "split=")))
        {
        uint32_t on = atoi(p + 6) != 0;
        if (&dpl_tick_split) dpl_tick_split = on;
        if (&dpl_render_split) dpl_render_split = on;
        if (&dpl_veh_split) dpl_veh_split = on;
        if (&dpl_rec_split) dpl_rec_split = on;
        if (&dpl_mat_split) dpl_mat_split = on;
        { extern uint32_t dpl_draw_timing __attribute__((weak)); if (&dpl_draw_timing) dpl_draw_timing = on; }
        }
    }
    {   /* par=0: the decomp handlers' parallel parts all on the game thread (dpl_par.c); par=1 back on */
        extern int dpl_par_enabled __attribute__((weak));
        if (&dpl_par_enabled && (p = strstr(buf, "par=")) && (p == buf || p[-1] == '\n' || p[-1] == ' '))
            dpl_par_enabled = atoi(p + 4) != 0;
    }
    {   /* tickcap=S: the game's catch-up cap per frame in seconds (DplMainLoop; 0.1 = the game's own), absent = 0.1 */
        extern float dpl_tick_cap_s __attribute__((weak));
        if (&dpl_tick_cap_s) {
            float cap = (p = strstr(buf, "tickcap=")) ? strtof(p + 8, NULL) : 0.1f;
            dpl_tick_cap_s = cap > 0.0f && cap <= 1.0f ? cap : 0.1f;
        }
    }
    g_garbcheck = (p = strstr(buf, "garbcheck=")) ? atoi(p + 10) != 0 : 0;
    if (g_garbcheck) g_garb_logged = 0;
    { extern int xd3d_garbcheck; xd3d_garbcheck = g_garbcheck; }   /* the constant uploads too (xd3d_dpl.inc) */
    g_defer_tex = (p = strstr(buf, "defertex=")) ? atoi(p + 9) != 0 : g_defer_tex_env;
    {   /* setuprt=0/1: programs chosen on the game's / the render thread; the ring drained first, so program_for
         * never runs on both */
        int v = (p = strstr(buf, "setuprt=")) ? atoi(p + 8) != 0 : g_setup_rt_env;
        if (v != g_setup_rt) { rq_drain(); g_setup_rt = v; RLOG("draw setup now on the %s thread\n", v ? "render" : "game's"); }
    }
    {   /* vscdelta=0/1, vsccheck=0/1 (above); switched on, the next record carries all 192 rows */
        int v = (p = strstr(buf, "vscdelta=")) ? atoi(p + 9) != 0 : g_vsc_delta_env;
        if (v && !g_vsc_delta) g_vsc_full = 1;
        g_vsc_delta = v;
        g_vsc_check = (p = strstr(buf, "vsccheck=")) ? atoi(p + 9) != 0 : 0;
        /* vscdedup=0/1 (xd3d_dpl.inc; default 1): uploads that re-write a constant row's own bits are dropped there */
        extern int xd3d_vsc_dedup __attribute__((weak));
        if (&xd3d_vsc_dedup) xd3d_vsc_dedup = (p = strstr(buf, "vscdedup=")) ? atoi(p + 9) != 0 : 1;
    }
    g_npoke = 0;
    for (const char *q = buf; (q = strstr(q, "poke=")) && g_npoke < 8; ) {   /* poke=ADDR:VALUE, VALUE hex or a float with a '.' */
        char *e;
        uint32_t a = (uint32_t)strtoul(q + 5, &e, 16);
        if (*e != ':') break;
        const char *v = e + 1;
        const char *sp = v; while (*sp && *sp != ' ' && *sp != '\n' && *sp != '\r') ++sp;
        int isf = memchr(v, '.', (size_t)(sp - v)) != NULL;
        uint32_t val;
        if (isf) { float fv = strtof(v, NULL); memcpy(&val, &fv, 4); } else val = (uint32_t)strtoul(v, NULL, 16);
        g_poke[g_npoke][0] = a; g_poke[g_npoke][1] = val; g_npoke++;
        RLOG("poke: [%08X] = %08X%s every frame (was %08X)\n", a, val, isf ? " (float)" : "", a >= 0x10000u && a < 0x84000000u ? X_M32(a) : 0u);
        q = sp;
    }
    {   /* vram=0/1; absent: the DPL_GPU_VRAM default */
        static int dflt = -1;
        if (dflt < 0) dflt = g_vram < 0 ? 1 : g_vram;
        int v = (p = strstr(buf, "vram=")) ? atoi(p + 5) != 0 : dflt;
        if (v != g_vram) { g_vram = v; rq_call(gpu_pool_switch_rt, NULL); }   /* the caches are the render thread's */
    }
    RLOG("rtrig.txt: rlog %d psdbg %u atv %u vram %d skipvs %u census %d shot %d spool %d occl %d vpclip %d vsfix %d (frame %u)\n", g_rlog, g_psdbg, g_atv, g_vram,
         g_nskipvs, g_census_req, g_shot_req, g_spool_every, g_occl, g_vpclip, g_vsfix, g_frame);
}

/* Clears of some colour channels only. D3D's flags name the channels (D3DCLEAR_TARGET_R 0x10, _G 0x20, _B
 * 0x40, _A 0x80) and the NV2A clears just those; vitaGL's glClear always clears all four (its clear
 * fragment program ignores the colour mask - the prototype port's note). DPL clears alpha alone in the
 * middle of a mission frame (flags 0x80, to 0, for its glow pass); as a full clear that wiped the city it
 * had just drawn to black inside the viewport - the black world, with the lit city still showing in the
 * letterbox bars the clear didn't reach. So those are a quad over the viewport through the channel mask. */
static GLuint g_clear_prog, g_clear_vbo;
static GLint g_clear_col = -1;
static float *g_clear_quad;
static void masked_clear_init(void)
{
    static const char vsrc[] = "float4 main(float2 xin0 : POSITION) : POSITION { return float4(xin0, 0.0, 1.0); }\n";
    static const char fsrc[] = "float4 main(uniform float4 xv_col) : COLOR { return xv_col; }\n";
    GLuint v = compile(GL_CG_VERTEX_SHADER_EXT, vsrc, "clear vs"), f = compile(GL_CG_FRAGMENT_SHADER_EXT, fsrc, "clear fs");
    g_clear_quad = (float *)gpu_alloc(8 * sizeof(float));
    if (!v || !f || !g_clear_quad) { RLOG("masked clears unavailable\n"); return; }
    static const float q[8] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    memcpy(g_clear_quad, q, sizeof q);
    g_clear_prog = glCreateProgram();
    glAttachShader(g_clear_prog, v);
    glAttachShader(g_clear_prog, f);
    glBindAttribLocation(g_clear_prog, 0, "xin0");
    glLinkProgram(g_clear_prog);
    glUseProgram(g_clear_prog);
    g_clear_col = glGetUniformLocation(g_clear_prog, "xv_col");
    glGenBuffers(1, &g_clear_vbo);
}
static void masked_clear(uint32_t channels, uint32_t color, int vx, int vy, int vw, int vh)
{
    if (!g_clear_prog) return;
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glColorMask(channels & 1 ? GL_TRUE : GL_FALSE, channels & 2 ? GL_TRUE : GL_FALSE, channels & 4 ? GL_TRUE : GL_FALSE, channels & 8 ? GL_TRUE : GL_FALSE);
    glViewport(vx, g_th - (vy + vh), vw, vh);
    sc_rect(vx, vy, vw, vh);                  /* the clear's rectangle, not a draw's clip left on */
    glUseProgram(g_clear_prog);
    glUniform4f(g_clear_col, ((color >> 16) & 0xFF) / 255.0f, ((color >> 8) & 0xFF) / 255.0f, (color & 0xFF) / 255.0f, (color >> 24) / 255.0f);
    glBindBuffer(GL_ARRAY_BUFFER, g_clear_vbo);
    vglBufferData(GL_ARRAY_BUFFER, g_clear_quad);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (const void *)0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);   /* the next draw sets its own state (apply_state) */
    gs_invalidate();
}

/* One clear, recorded by xd3d_r_clear and done by exec_clear */
typedef struct { uint32_t channels, color, stencil; GLbitfield bits; float z; int vp[4], full; } rclear_t;
static void exec_clear(uint8_t *pl)
{
    const rclear_t *k = (const rclear_t *)pl;
    int vx = k->vp[0], vy = k->vp[1], vw = k->vp[2], vh = k->vp[3];
    if (k->channels && k->channels != 0xF) masked_clear(k->channels, k->color, vx, vy, vw, vh);
    if (!k->bits) return;
    uint32_t color = k->color;
    if (k->bits & GL_COLOR_BUFFER_BIT)
        glClearColor(((color >> 16) & 0xFF) / 255.0f, ((color >> 8) & 0xFF) / 255.0f, (color & 0xFF) / 255.0f, (color >> 24) / 255.0f);
    if (k->bits & GL_DEPTH_BUFFER_BIT) glClearDepthf(k->z);
    if (k->bits & GL_STENCIL_BUFFER_BIT) glClearStencil((GLint)k->stencil);
    /* vitaGL implements the scissor test with stencil passes: each enable or disable makes the next draw draw a
     * full-screen quad (or two) into the stencil buffer first (update_scissor_test). The prototype measured it
     * per draw as two extra GPU draws a draw. A clear covering the screen needs no scissor at all. */
    if (!k->full) sc_rect(vx, vy, vw, vh);
    else sc_off();
    glDepthMask(GL_TRUE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glStencilMask(0xFF);
    glClear(k->bits);
    gs_invalidate();                          /* depth, colour and stencil masks changed above */
}

void xd3d_r_clear(uint32_t flags, uint32_t color, float z, uint32_t stencil)
{
    if (g_clrlog > 0) {
        g_clrlog--;
        RLOG("clear #%u.%u flags %X color %08X rt %s viewport %u,%u %ux%u\n", g_frame, g_draw_index, flags, color,
             target_is_backbuffer() ? "back buffer" : "offscreen (skipped)", xd3d_state.vp_x, xd3d_state.vp_y, xd3d_state.vp_w, xd3d_state.vp_h);
    }
    if (!g_on || g_noclr) return;
    if (!target_is_backbuffer()) { if (!glr_enter()) return; }   /* gxm31: a clear of a target of ours */
    else if (g_glr_rec) glr_leave();
    else if (__builtin_expect(g_own_st == 1, 0)) own_emit();   /* gxm108 */
    GLbitfield bits = 0;
    uint32_t channels = (flags >> 4) & 0xF;              /* R G B A */
    if (channels == 0xF) bits |= GL_COLOR_BUFFER_BIT;
    {   /* every distinct clear the game makes, once */
        static struct { uint32_t flags, color, zb, stencil; } seen[24]; static unsigned ns;
        uint32_t zb; memcpy(&zb, &z, 4);
        unsigned i;
        for (i = 0; i < ns; ++i) if (seen[i].flags == flags && seen[i].color == color && seen[i].zb == zb && seen[i].stencil == stencil) break;
        if (i == ns && ns < 24) {
            seen[ns].flags = flags; seen[ns].color = color; seen[ns].zb = zb; seen[ns].stencil = stencil; ns++;
            RLOG("clear flags %X color %08X z %g (%08X) stencil %u, viewport %u,%u %ux%u\n", flags, color, (double)z, zb, stencil,
                 xd3d_state.vp_x, xd3d_state.vp_y, xd3d_state.vp_w, xd3d_state.vp_h);
        }
    }
    if ((flags & X_D3DCLEAR_ZBUFFER) && g_clrz) bits |= GL_DEPTH_BUFFER_BIT;
    if (flags & X_D3DCLEAR_STENCIL) bits |= GL_STENCIL_BUFFER_BIT;
    /* D3D clears the viewport rectangle */
    const xd3d_state_t *s = &xd3d_state;
    int vx = g_ox + (int)lroundf(s->vp_x * g_sx), vw = (int)lroundf(s->vp_w * g_sx);
    int vy = g_oy + (int)lroundf(s->vp_y * g_sy), vh = (int)lroundf(s->vp_h * g_sy);
    if (vw <= 0 || vh <= 0) { vx = g_ox; vy = g_oy; vw = (int)(640 * g_sx); vh = (int)(480 * g_sy); }
    if (!bits && !(channels && channels != 0xF)) return;
    rclear_t *k = (rclear_t *)rq_begin(sizeof *k);
    k->channels = channels; k->color = color; k->stencil = stencil; k->bits = bits; k->z = z;
    k->vp[0] = vx; k->vp[1] = vy; k->vp[2] = vw; k->vp[3] = vh;
    k->full = vx <= 0 && vy <= 0 && vx + vw >= g_vw && vy + vh >= g_vh;   /* the part shown (the render scale) */
    rq_commit(exec_clear);
}

/* census=1: one line into the census buffer */
static void cz(const char *fmt, ...)
{
    if (!g_cbuf || g_cbuf_n >= CBUF_CAP - 1) return;
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(g_cbuf + g_cbuf_n, CBUF_CAP - g_cbuf_n, fmt, ap);
    va_end(ap);
    if (k > 0) g_cbuf_n = g_cbuf_n + (unsigned)k < CBUF_CAP ? g_cbuf_n + (unsigned)k : CBUF_CAP - 1;
}
/* gxm28 UNDRAWN TARGET DRAWS: the game's offscreen colour targets (the glow chain's) are never drawn here (DSKIP
 * "offscreen"), so a back-buffer draw that samples one of their surfaces reads memory nothing wrote this frame - the glow
 * composite over the pause map (vs 0031A318, R430: ~7 ms of GPU a frame). ud_note keeps each such target's surface range
 * (its data word, D3D's Data at +4, over its size) as its draws are skipped; ud_is says whether a texture's data falls in
 * one. dpl_skip_undrawn (exported, = 2, menu UNDRAWN TARGET DRAWS, rtrig skipundrawn=): 1 skips a back-buffer draw whose
 * every bound texture reads one, 2 one where any does. 0: no per-draw work (only the offscreen draws note their target). */
int dpl_skip_undrawn = 2;                   /* gxm30: ANY by default (R435 speed + night A/B: the haze gone, 8-12 ms of GPU) */
#define UD_MAX 8u
static struct { uint32_t lo, hi, frame; } g_ud[UD_MAX];
static unsigned g_ud_n, g_ud_seen, g_ud_skip;   /* surfaces known; since the 5 s line: back-buffer draws reading one, skipped */
static void ud_note(void)
{
    if (!g_rt) return;
    const uint32_t d = X_M32(g_rt + 4) & 0x03FFFFFFu, f = X_M32(g_rt + 12), sz = X_M32(g_rt + 16);
    uint32_t bytes;
    if (sz) bytes = ((((sz >> 24) & 0xFFu) + 1u) * 64u) * (((sz >> 12) & 0xFFFu) + 1u);   /* linear: pitch x height */
    else {
        SceGxmTextureFormat g; int bpp = 32, lin, dxt;
        if (xbox_to_gxm(X_FMT_FORMAT(f), &g, &bpp, &lin, &dxt) < 0) bpp = 32;
        bytes = (((1u << X_FMT_USIZE(f)) * (1u << X_FMT_VSIZE(f))) * (uint32_t)bpp) / 8u;
    }
    unsigned i, old = 0;
    for (i = 0; i < g_ud_n; ++i) if (g_ud[i].lo == d) { g_ud[i].hi = d + bytes; g_ud[i].frame = g_frame; return; }
    if (g_ud_n < UD_MAX) i = g_ud_n++;
    else { for (i = 1; i < UD_MAX; ++i) if (g_ud[i].frame < g_ud[old].frame) old = i; i = old; }
    g_ud[i].lo = d; g_ud[i].hi = d + bytes; g_ud[i].frame = g_frame;
}
static int ud_is(uint32_t h)
{
    const uint32_t d = X_M32(h + 4) & 0x03FFFFFFu;
    if (dpl_glow_real && g_glr_n && glr_find(d, -1, -1, 1)) return 0;   /* gxm31: a target of ours, drawn */
    for (unsigned i = 0; i < g_ud_n; ++i) if (d >= g_ud[i].lo && d < g_ud[i].hi && g_frame - g_ud[i].frame < 120u) return 1;
    return 0;
}

/* A draw of the census frame: drawn (why NULL) or why it was not, its programs, state and first two
 * textures; the hyperlow shells' program (00316F50) with its g_HyperLowParams (c15) too. */
/* gxm49 SPEED BLUR diagnostic: on a census line of a draw with the speed blur / glow chain's vertex program (vs 0x31A318,
 * drawn, real or skipped), its constants and first vertices, so the taps' coordinates can be computed: the program's
 * taps are c96..c111 (D3D c0..c15) x v2, its position c112..c115 (D3D c16..c19) x v0, c95 (D3D c-1) its fog / diffuse
 * constant. Rows 95..115 as values (N14: evaluated copies), then v0 / v2 for the first (up to) 6 vertices of a
 * non-indexed draw (`data` = its start vertex), as setup_attributes reads them, or the register's persistent value. */
static void census_vs_dump(int indexed, uint32_t count, uint32_t data)
{
    float r[21][4];
#if DPL_N14
    xd3d_vsc_values(&r[0][0], 95u, 21u);
#else
    memcpy(r, &xd3d_state.vsc[95][0], sizeof r);
#endif
    cz(" vsc95..115");
    for (unsigned i = 0; i < 21u; ++i) cz(" %g,%g,%g,%g", (double)r[i][0], (double)r[i][1], (double)r[i][2], (double)r[i][3]);
    if (indexed) { cz(" (indexed: no vertices)"); return; }
    const uint32_t vaf = xd3d_state.vaf;
    if (!vaf) { cz(" (no vertex attribute format)"); return; }
    const float (*cur)[4] = xd3d_current_attributes();
    const uint32_t n = count < 6u ? count : 6u;
    static const unsigned regs[2] = { 0u, 2u };
    for (unsigned k = 0; k < 2u; ++k) {
        const unsigned reg = regs[k];
        const uint32_t e = vaf + reg * 16u, stream = X_M32(e), offset = X_M32(e + 4), fmt = X_M32(e + 8);
        GLint size; GLenum type; GLboolean norm; int special;
        const int g = gl_attr(fmt, &size, &type, &norm, &special);
        if (g < 0) { cz(" v%u fmt %02X?", reg, fmt); continue; }
        if (g == 0 || stream >= 4u || !xd3d_state.stream_vb[stream]) {
            if (cur) cz(" v%u reg %g,%g,%g,%g", reg, (double)cur[reg][0], (double)cur[reg][1], (double)cur[reg][2], (double)cur[reg][3]);
            else cz(" v%u reg ?", reg);
            continue;
        }
        const uint32_t stride = xd3d_state.stream_stride[stream], sd = X_M32(xd3d_state.stream_vb[stream] + 4);
        const uint32_t a = (xd3d_state.up_draw ? sd : (0x80000000u | sd)) + data * stride;
        const uint8_t *host = n ? (const uint8_t *)guest_span(a, n * (stride ? stride : 16u)) : NULL;
        if (!host) { cz(" v%u at %08X?", reg, a); continue; }
        float v[6][4];
        repack_attr(fmt, host + offset, stride, n, &v[0][0]);
        cz(" v%u(s%u +%u f%02X)", reg, stream, offset, fmt);
        for (uint32_t i = 0; i < n; ++i) cz(" %g,%g,%g,%g", (double)v[i][0], (double)v[i][1], (double)v[i][2], (double)v[i][3]);
    }
}
/* gxm54 FAST SHADOWS, the GPU half (research/gpu_fastshadow_1121/ANSWERS_GPU.txt 4c1613289c52; Material's design
 * decomp/results/fast_shadows_1121; the user's yes, 11-22). SHADOWS FULL re-lights the whole lit list with the sun zeroed
 * (the mode-8 walk, 190-422 draws a frame). FAST skips that walk (Material's half: dpl_rendersplit_hle.c, int
 * dpl_fast_shadows, default 0) and calls xd3d_r_shadow_quad(K) in its place: ONE quad over the game's viewport that multiplies
 * the colour by K where the shadow volumes left stencil >= 1.
 * - stencil: ref 1 LEQUAL stencil (1 <= stencil), read mask FF, ops KEEP, write mask 0 (the volumes' marks stay);
 * - no depth test, no depth write;
 * - colour: RGB only (alpha holds bin 21's soft mask, read later by the glow); blend dst = dst x K (ZERO, SRC_COLOR).
 * A dedicated record on the xd3d_r_clear precedent: the game's xd3d_state and its caches never see it, the masked clear's
 * constant-colour program (g_clear_prog) draws it, and gs_invalidate after makes the next game draw send its own state
 * again. It is recorded IN ORDER in the same ring by the thread running the walk (the region thread or the game thread;
 * rq_begin closes a held DRAW MERGE first). It carries no vertex constants (vscdelta / N14 / gxm50 untouched), no textures,
 * no alpha test. Only on the game's frame: when the game draws into an offscreen target of its own, no quad, one [fail]
 * line and a count. The viewport goes through the per-frame mapping (g_ox / g_oy / g_sx / g_sy: letterbox crop, PICTURE,
 * RENDER SCALE), exactly as the clear's. NOT EXACT (Material's README). With dpl_fast_shadows 0 nothing calls it: no record.
 * dpl_render_shq = 1 is the capability (the N14 pattern): the Port's FAST SHADOWS row is refused or hidden without it. */
int dpl_render_shq = 1;
typedef struct { float k[3]; int vp[4]; } rshq_t;
static unsigned g_shq_n, g_shq_refused, g_shq_badk, g_shq_noprog;   /* recorded, not the game's frame, K not finite, no program */
static float g_shq_k[3];
static void exec_shadow_quad(uint8_t *pl)
{
    const rshq_t *q = (const rshq_t *)pl;
    if (!g_clear_prog) { g_shq_noprog++; return; }
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glDisable(GL_CULL_FACE);
    glEnable(GL_STENCIL_TEST);
    glStencilFunc(GL_LEQUAL, 1, 0xFF);        /* passes where 1 <= stencil: the volumes' marks (the game's own func path) */
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glStencilMask(0x00);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ZERO, GL_SRC_COLOR);       /* dst x K */
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
    glViewport(q->vp[0], g_th - (q->vp[1] + q->vp[3]), q->vp[2], q->vp[3]);
    sc_rect(q->vp[0], q->vp[1], q->vp[2], q->vp[3]);
    glUseProgram(g_clear_prog);
    glUniform4f(g_clear_col, q->k[0], q->k[1], q->k[2], 1.0f);
    glBindBuffer(GL_ARRAY_BUFFER, g_clear_vbo);
    vglBufferData(GL_ARRAY_BUFFER, g_clear_quad);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (const void *)0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glStencilMask(0xFF);
    gs_invalidate();                          /* blend, stencil, depth, cull, masks and viewport: the next draw sends its own */
}
void xd3d_r_shadow_quad(const float k[3]);
void xd3d_r_shadow_quad(const float k[3])
{
    if (!g_on) return;
    if (!target_is_backbuffer()) {            /* the quad belongs on the game's frame, where the volumes marked the stencil */
        if (!g_shq_refused++) RLOG("[fail] FAST SHADOWS: a shadow quad while the game draws into its offscreen target %08X: not drawn (counted)\n", g_rt);
        return;
    }
    if (g_glr_rec) glr_leave();               /* gxm31: the records back to the game frame, as a back-buffer clear does */
    float kk[3];
    for (int i = 0; i < 3; ++i) {
        const float v = k ? k[i] : 0.0f;
        if (!k || !(v == v) || v > 3.0e38f || v < -3.0e38f) {
            if (!g_shq_badk++) RLOG("[fail] FAST SHADOWS: K is not finite (%g %g %g): no quad (counted)\n",
                                    k ? (double)k[0] : 0.0, k ? (double)k[1] : 0.0, k ? (double)k[2] : 0.0);
            return;
        }
        kk[i] = v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;   /* a darkening: 0..1 (Material clamps to 0.4..1) */
    }
    if (__builtin_expect(dpl_movie_live, 0)) {   /* port (12-26, research/port_moviefastsh_1226): K comes from the sun alone, fitted to the game's own ambient; MOVIE LIGHT (movie_env) has another ambient
         * and sun, the same in both eras. Its own K, measured on the user's two pictures of one place (SHADOWS FULL against FAST), = ambient / (ambient + 0.26 x sun); by the day's share, as movie_env mixes the light */
        static const float mk[3] = { 0.63f, 0.65f, 0.71f };
        const float d = dpl_movie_k > 0.0f ? dpl_movie_k < 1.0f ? dpl_movie_k : 1.0f : 0.0f;
        for (int i = 0; i < 3; ++i) kk[i] += (mk[i] - kk[i]) * d;
    }
    /* the game's viewport through the per-frame mapping, as xd3d_r_clear */
    const xd3d_state_t *s = &xd3d_state;
    int vx = g_ox + (int)lroundf(s->vp_x * g_sx), vw = (int)lroundf(s->vp_w * g_sx);
    int vy = g_oy + (int)lroundf(s->vp_y * g_sy), vh = (int)lroundf(s->vp_h * g_sy);
    if (vw <= 0 || vh <= 0) { vx = g_ox; vy = g_oy; vw = (int)(640 * g_sx); vh = (int)(480 * g_sy); }
    if (g_census_on)
        cz("%4u %-9s K %.3f,%.3f,%.3f viewport %u,%u %ux%u -> %d,%d %dx%d (gxm54 FAST SHADOWS: stencil >= 1, dst x K, RGB)\n",
           g_census_n++, "shadowq", (double)kk[0], (double)kk[1], (double)kk[2], s->vp_x, s->vp_y, s->vp_w, s->vp_h, vx, vy, vw, vh);
    rshq_t *q = (rshq_t *)rq_begin(sizeof *q);
    q->k[0] = kk[0]; q->k[1] = kk[1]; q->k[2] = kk[2];
    q->vp[0] = vx; q->vp[1] = vy; q->vp[2] = vw; q->vp[3] = vh;
    rq_commit(exec_shadow_quad);
    g_shq_n++;
    g_shq_k[0] = kk[0]; g_shq_k[1] = kk[1]; g_shq_k[2] = kk[2];
}

static void census_draw(const char *why, int indexed, uint32_t prim, uint32_t count, uint32_t data)
{
    xd3d_ps_sync();                                     /* gxm31: a skipped draw's own constants (DSKIP comes before the draw's sync) */
    const xd3d_state_t *s = &xd3d_state;
    uint32_t vs = s->vs_program, va = 0;
    if (vs & 1) { const dpl_vs_source *src = vs_source(X_M32((vs & ~1u) + 12)); va = src ? src->va : 0; }
    uint32_t at = xd3d_alpha_test();
    cz("%4u %-9s rt %08X vs %08X ps %08X p%u%s n%-5u z%u%u f%03X b%u %03X %03X at%u/%u/%02X cull %03X mask %08X",
       g_census_n++, why ? why : "drawn", g_rt, va ? va : vs, s->ps_def, prim, indexed ? "i" : "", count, s->z_enable, s->z_write,
       s->z_func, s->alpha_blend, s->src_blend, s->dst_blend, (at >> 16) & 1, (at >> 8) & 7, at & 0xFF, s->cull, s->color_mask);
    if (g_glr_rec) cz(" real%u", g_glr_rec);           /* gxm31: into a target of ours */
    cz(" vp %u,%u %ux%u", s->vp_x, s->vp_y, s->vp_w, s->vp_h);   /* H6: the D3D viewport this draw has (VIEWPORT RESET ON TARGET SWITCH) */
    {   float mn, mx, zc[2];                            /* the game's depth clip window, in z/w (zclip_window) */
        vp_depth(&mn, &mx);
        int z = zclip_window(mn, mx, zc);
        if (z > 0) cz(" zclip %.5f-%.5f", (double)zc[0], (double)(zc[0] + 1.0f / zc[1]));
        else if (z < 0) cz(" zclip empty"); }
    for (unsigned t = 0; t < 4; ++t) {
        uint32_t h = s->texture[t];
        if (!h) { cz(" t%u -", t); continue; }
        uint32_t f = X_M32(h + 12);
        cz(" t%u %ux%u/%02X@%08X", t, 1u << X_FMT_USIZE(f), 1u << X_FMT_VSIZE(f), X_FMT_FORMAT(f), h);
        if (ud_is(h)) cz("!undrawn[data %08X]", X_M32(h + 4));   /* gxm28: reads an offscreen target we never draw */
        { const unsigned gs_ = glr_stage_of(h);
          if (gs_) {
              cz(gs_ == GLR_BB ? "!real[game frame]" : "!real[%u]", gs_);   /* gxm31 */
              /* gxm41: the stage's address U / V and MAG / MIN / MIP filters (NV2A codes: 1 point, 2 linear), as glr_bind uses them */
              cz("{ts %u,%u,%u,%u,%u}", xd3d_texture_state(t, 0), xd3d_texture_state(t, 1), xd3d_texture_state(t, 3),
                 xd3d_texture_state(t, 4), xd3d_texture_state(t, 5));
          } }
        if (h < 0x80000000u)                            /* a header outside the game's pool (D3D-created, or not a texture) */
            cz("[common %08X data %08X lock %08X fmt %08X size %08X]", X_M32(h), X_M32(h + 4), X_M32(h + 8), f, X_M32(h + 16));
    }
    {   /* the combiner constants: stage 0 / 1's first (c0 c1: the cars' paint shader blends by c0.a) and second (c8 c9:
         * gxm29, psc[8 + stage] - the speed blur 00313A10 reads t1 * c8 and t3 * c9) */
        static const unsigned ck[4] = { 0, 1, 8, 9 };
        for (unsigned k = 0; k < 4; ++k) {
            const float *c = s->psc[ck[k]];
            cz(" c%u %.2f,%.2f,%.2f,%.2f", ck[k], (double)c[0], (double)c[1], (double)c[2], (double)c[3]);
        }
    }
    if (va == 0x00316F50u) {
        const float *c = s->vsc[96 + 15];
#if DPL_N14
        if (xd3d_vsc_tok(96u + 15u)) cz(" hl token");   /* gxm47 N14 (not a W slot; guarded anyway) */
        else
#endif
        cz(" hl %g %g %g %g", (double)c[0], (double)c[1], (double)c[2], (double)c[3]);
    }
    if (va == 0x0031A318u) census_vs_dump(indexed, count, data);   /* gxm49 */
    cz("\n");
}
#include "gxm/merge.inc"                   /* draw merging: a draw joins the record before it (dpl_draw_merge) */
#include "gxm/series.inc"                  /* gxm69 DRAW SERIES: a draw with the state of the one before joins its record (dpl_draw_series) */
/* gxm105 (above g_v2_on): 1 before the walk, 0 at its end; the thread that records its draws. 1: every volume draw until (0) takes both faces. 0: not now, both walks as today.
 * What is held goes out at both ends: a draw of the walk and one outside it can hold the same D3D state, and se_match compares that, not rstate_t */
int xd3d_r_vol2s(int on)
{
    if (!on && !g_v2_on) return 0;
    const int want = on && !g_v2_bad && !g_glr_rec && !g_noz && !g_mg_mode && !dpl_draw_merge && (rt_direct() || !dpl_render_rg_busy || rg_thread());
    if (!want && !g_v2_on) return 0;
    se_cut();
    if (g_v2_on) g_v2_n += g_draw_index - g_v2_at;
    g_v2_on = want; g_v2_at = g_draw_index;
    return want;
}
#include "gxm/flare.inc"                   /* gxm78 FLARE TEST: the game's D3D visibility test (dpl_flare_test); xd3d_r_visibility_* */

#define OWN_PART 1
#include "gxm/ownfx.inc"                   /* gxm108 GLOW, SPEED BLUR: our own (dpl_own_glow, dpl_own_blur) */
#define HD_PART 1
#include "gxm/hdswap.inc"                  /* port (12-26) HD MODELS (dpl_hdmodels): the file, which draws */
#define DSKIP(why_) do { if (g_census_on) census_draw(why_, indexed, prim, count, data); g_stats_skipped++; g_se_now = 0; g_se_in = 0; return; } while (0)   /* (gxm69, gxm75) */

void xd3d_r_draw(xctx *c, int indexed, uint32_t prim, uint32_t count, uint32_t data)
{
    (void)c;
    if (!g_on) return;
    if (!target_is_backbuffer()) { if (!glr_enter()) { ud_note(); if (__builtin_expect(dpl_own_glow | dpl_own_blur | dpl_pic_live, 0)) own_see(0); DSKIP("offscreen"); } }   /* gxm28: its target's surface noted (ud_note); gxm31: or drawn */
    else if (g_glr_rec) glr_leave();               /* gxm31: back to the game frame */
    {   /* a full-width viewport centred in the 480 lines, shorter than them: the in-game letterbox (the frame class
         * GAME / MENU reads it). Before the filters below, so a filtered draw (nodraw=, skipvs=, the draw range) still
         * counts: nodraw=1 used to make every game frame a menu one, and the draw passes then ran inline. */
        const xd3d_state_t *s = &xd3d_state;
        if (s->vp_x == 0 && s->vp_w == 640 && s->vp_h >= 240 && s->vp_h < 480 && s->vp_y * 2 + s->vp_h == 480) { g_lb_y = (int)s->vp_y; g_lb_h = (int)s->vp_h; }
    }
    if (dpl_skip_undrawn && g_ud_n) {             /* gxm28 UNDRAWN TARGET DRAWS (after the letterbox: a skipped draw still counts there) */
        unsigned bound = 0, und = 0;
        for (unsigned t = 0; t < 4; ++t) { const uint32_t h = xd3d_state.texture[t]; if (h) { bound++; und += ud_is(h); } }
        if (und) {
            g_ud_seen++;
            if (dpl_skip_undrawn == 2 || und == bound) { g_ud_skip++; if (__builtin_expect(g_own_st == 1, 0)) own_see(1); DSKIP("undrawn target"); }
        }
    }
    if (__builtin_expect(g_own_st == 1, 0)) own_emit();   /* gxm108: the chain is over, this is the HUD's first draw */
    static unsigned tsample_;
    /* r268: this draw timed (TP, the attrs split, gxm4's XR parts): 1 in TSAMPLE, only with the render thread
     * profiler on (gxm/gxm_prof.inc dpl_gxm_prof) - a timed draw reads the clock ~22 times, ~16 us of the
     * recording thread, ~2 us a draw on average (g015, 2026-10-22) */
    const int tim_ = dpl_gxm_prof && (tsample_++ % TSAMPLE) == 0u;
    uint64_t t0 = tim_ ? sceKernelGetProcessTimeWide() : 0u, tl_ = t0;
    XR_BEGIN(tim_, t0);                            /* gxm_prof.inc: the record side's parts, in the timed draws */
    if (__builtin_expect(dpl_draw_merge != g_mg_mode, 0)) mg_mode_check();   /* gxm/merge.inc */
    unsigned draw_no = g_draw_index++;
    if (g_nodraw || draw_no < g_draw_lo || draw_no >= g_draw_hi || (g_skip_alpha_only && !(xd3d_state.color_mask & 0x00010101u))) DSKIP("filtered");
    uint32_t vs = xd3d_state.vs_program;
    if (xd3d_state.vs_addr) {                 /* latched vs resident program (g_vsfix) */
        uint32_t r = xd3d_vs_resident(xd3d_state.vs_addr - 1);
        if (r == vs) g_vsl_f[0]++;
        else if (!r) g_vsl_f[2]++;
        else { g_vsl_f[1]++; if (g_vsfix) xd3d_state.vs_program = vs = r; }
    } else {
        g_vsl_f[3]++;
    }
    if (!(vs & 1)) { RONCE("fixed-function (FVF) draw not handled yet\n"); DSKIP("fvf"); }
    uint32_t fnv = X_M32((vs & ~1u) + 12);
    xd3d_ps_sync();
    uint32_t def = xd3d_state.ps_def;
    if (!def) { RONCE("draw without a pixel shader (fixed-function combiners not handled yet)\n"); DSKIP("no-ps"); }
    /* the vertex source: the last one again while the program is the same (the recording threads take turns, so one
     * memo serves them; the render thread's program_for keeps its own lookup) */
    static uint32_t src_fnv; static const dpl_vs_source *src_last;
    const dpl_vs_source *src = src_last && src_fnv == fnv ? src_last : (src_fnv = fnv, src_last = vs_source(fnv));
    if (src) for (unsigned k = 0; k < g_nskipvs; ++k) if (src->va == g_skipvs[k]) DSKIP("skipvs");
    /* CAR LIGHT GLOWS off (r212 as "lamp glows"; the user, r212: they are the cars' light glows): vertex program 0x318440
     * (the coordinator: one additive 6-index quad each, texture 0x814DA1D4, ps 0x313380), ~41 a frame in traffic.
     * LAMP GLOWS off (r213): the street / building lamps' halos - additive quads (src SRCALPHA, dst ONE, D3DPT_QUADLIST)
     * of program 0x314FE0, which also draws the sky dome and other sprites with alpha blending (census lampglow_night,
     * 2026-10-20: skipvs=00314FE0 took the halos and the sky; draw 273 = 43 additive quads, 64x64 texture). The draw's
     * state setup has run, so skipping a draw changes nothing else. */
    if (src && !dpl_car_glows && src->va == 0x00318440u) DSKIP("car-glow");
    /* 0x314FE0's additive quads are both the lamps' halos and the cars' HEADLIGHT glows (census headlight_night, r214:
     * draw 236 = 2 quads with a 64x128 texture at the car's front, draw 237 = the halos' 64x64 one): told apart by the
     * texture's shape - 64x128 goes with CAR LIGHT GLOWS, the rest with LAMP GLOWS */
    if (src && (!dpl_lamp_glows || !dpl_car_glows) && src->va == 0x00314FE0u && prim == 8u && xd3d_state.alpha_blend
        && xd3d_state.dst_blend == 1u) {
        const uint32_t th = xd3d_state.texture[0], tf = th ? X_M32(th + 12) : 0u;
        const int head = th && X_FMT_USIZE(tf) == 6u && X_FMT_VSIZE(tf) == 7u;
        if (head ? !dpl_car_glows : !dpl_lamp_glows) DSKIP(head ? "car-glow" : "lamp-glow");
    }
    if (!src) { static uint32_t told[32]; static unsigned nt; unsigned i; for (i = 0; i < nt; ++i) if (told[i] == fnv) break;
        if (i == nt && nt < 32) { told[nt++] = fnv; RLOG("no translation of vertex program fnv %08X\n", fnv); }
        DSKIP("no-vs"); }
    /* the game's depth clip planes (zclip_window): the zclip program variant, key bit 8 next to the alpha test */
    const int zcl = dpl_rec_fast ? zclip_pre() : (g_zcl_pre.ok = 0, zclip_now());
    if (zcl < 0) { g_zclip_empty++; DSKIP("zclip"); }
    if (__builtin_expect(dpl_rain_live, 0) && !g_rain_done && (src->va == 0x00319158u || src->va == 0x003199D8u || src->va == 0x0031A318u)) rain_emit();   /* gxm97: before the HUD / the glow */
    uint32_t zbit = (zcl > 0 ? 0x100u : 0u) | fog_key() | wet_key(src->va, def);   /* gxm96: bits 16-17; gxm93: bits 11..13 */
    if (__builtin_expect(dpl_movie_live, 0) && !dpl_rain_live && src->va == WET_SKY_VA && count != 216u) zbit &= ~WET_KEYS;   /* port (12-26): the dome only (216 vertices in both eras): the sun and the clouds share its program */
    if (__builtin_expect(dpl_car_env != 0, 0) && src->va == 0x00318C60u) zbit |= car_key(def);   /* port (12-26) CAR REFLECTIONS: bit 18 */
    uint32_t bgra = 0, odd = 0;
    float rect[4][4] = {{0}};
    program_t *p = NULL;
    /* setup_rt: the program is chosen on the render thread (setup_on_rt) - the pass over the inputs below gives
     * the bgra / odd this first pass would, and the texture requests hold the stages' formats */
    XR(XR_HEAD);
    const int srt = g_setup_rt && g_rthread && g_defer_tex;
    if (!srt) {
        if (setup_attributes(src, 0, 0, &bgra, &odd, 0) < 0) DSKIP("attrs");
        uint32_t swap = 0;
        for (unsigned t = 0; t < 4; ++t) {
            swap |= stage_swap(t) << t;
            swap |= stage_cube(t) << (8 + t);               /* bits 8..11: sampled as a cube map (ps_text) */
            uint32_t h = xd3d_state.texture[t];
            if (h && stage_linear(t)) {
                uint32_t size = X_M32(h + 16);
                if (dpl_glow_real && g_glr_n && glr_stage(t) == GLR_BB) size = glr_bb_size(size);   /* gxm106 */
                swap |= 0x10u << t;
                rect[t][0] = 1.0f / (float)((size & 0xFFF) + 1);
                rect[t][1] = 1.0f / (float)(((size >> 12) & 0xFFF) + 1);
            }
        }
        p = program_for(fnv, def, bgra, swap, odd, atest_key() | zbit | flat_key());
        if (!p) DSKIP("program");
    }
    XR(XR_SETUP);
    TP(0);

    /* the primitive, and the record: the vertex constants, the combiner constants and (quad lists) the
     * rewritten indices trail it */
    uint32_t n = count;
    GLenum mode = gl_prim(prim, &n);
    if (!mode || !n) { RONCE("primitive %u not handled\n", prim); DSKIP("prim"); }
    int c_rec = p ? p->c_n : 192;
    if (srt) { unsigned si = (unsigned)(src - dpl_vs_sources); if (si < sizeof g_src_cn && g_src_cn[si]) c_rec = g_src_cn[si] - 1; }
    /* vscdelta: only the rows changed since the last recorded draw (all 192 the first time) */
    const int vdelta = g_vsc_delta, vchk = vdelta && g_vsc_check;
    uint32_t v_lo = 0, v_n = (uint32_t)c_rec;
    if (vdelta) {
        uint32_t lo = xd3d_state.vsc_dirty_lo, hi = xd3d_state.vsc_dirty_hi > 192u ? 192u : xd3d_state.vsc_dirty_hi;
        if (g_vsc_full) { v_lo = 0; v_n = 192; }
        else if (lo < hi) { v_lo = lo; v_n = hi - lo; }
        else v_n = 0;
    }
    /* gxm47 N14: the token entries for the rows this record copies (delta: [v_lo, v_lo + v_n); whole: [0, c_rec) when copied),
     * right after the vsc rows - never at the payload's end, where gxm/merge.inc's mg_append grows a held record */
#if DPL_N14
    const uint32_t tok_lo = vdelta ? v_lo : 0u;
    const uint32_t tok_rows = vdelta ? v_n : ((!p || p->u_c >= 0) ? (uint32_t)c_rec : 0u);
    const unsigned tok_n = xd3d_state.vsc_ntag ? xd3d_n14_span(tok_lo, tok_rows, NULL, 0) : 0u;
    const uint32_t tok_bytes = (uint32_t)sizeof(xd3d_vtok_t);
#else
    const unsigned tok_n = 0u;
    const uint32_t tok_bytes = 0u;
#endif
    uint32_t vsc_off = ((uint32_t)sizeof(rdraw_t) + 15u) & ~15u, tok_off = vsc_off + v_n * 16u,
             vchk_off = tok_off + tok_n * tok_bytes;
    uint32_t psc_off = vchk_off + (vchk ? (uint32_t)c_rec * 16u : 0u);
    /* indices trail the record too, quad lists rewritten and the rest copied: the GPU reads them a frame or
     * more later, and guest RAM is CPU-cached, not coherent with it, and rewritten when the city streams a
     * region into a reused buffer (DPL_IDX_DIRECT=1: the guest's own, as before) */
    static int idx_direct = -1;
    if (idx_direct < 0) { const char *e = getenv("DPL_IDX_DIRECT"); idx_direct = e && atoi(e); }
    /* gxm45 (gxm/recside.inc item 5, dpl_rec_lidx): late indices - not for quad lists (rewritten here), user-pointer draws
     * (the caller's memory), merged draws (gxm/merge.inc reads the record's copy) or inputs not deferred */
    const int lidx_ = dpl_rec_lidx && indexed && prim != 8u && !idx_direct && !xd3d_state.up_draw && !g_mg_mode && g_defer_inputs
                      ? (dpl_rec_lidx == 2 ? 2 : 1) : 0;
    uint32_t qidx_off = psc_off + 18u * 16u, qbytes = prim == 8 ? n * 2u : (indexed && !idx_direct && lidx_ != 1 ? count * 2u : 0);
    /* dpl_up_defer: a user-pointer draw's vertices (stream 0 only, the range the draw uses) copied into the record, so
     * its inputs are made on the render thread like any deferred draw - they were converted here (~100 draws, 6 ms a
     * frame in traffic, r238). A draw with inputs from another stream keeps the old path. */
    uint32_t up_first = 0, up_bytes = 0, up_off = 0;
    const uint8_t *up_src = NULL;
    if (xd3d_state.up_draw && dpl_up_defer && g_defer_inputs && g_float4_all && !idx_direct)
        up_src = up_draw_range(src, indexed, count, data, &up_first, &up_bytes);
    if (up_src) up_off = (qidx_off + qbytes + 15u) & ~15u;
    /* gxm/merge.inc: the draw joins the held record (no record of its own); verify: it joins the side group too */
    int mg_joined = 0;
    const int hd_ = __builtin_expect(dpl_hdmodels != 0, 0) ? hd_see(src->va, indexed, prim, count, data) : 0;   /* port (12-26) HD MODELS */
    if (__builtin_expect(hd_, 0)) { if (dpl_render_rg_busy | dpl_render_s_watch) rg_guard(); se_cut(); }   /* as rq_begin: the ring is ours, then the held record (a series', DRAW MERGE's) goes out; the next draw starts its own (BA483) */
    if (g_mg_mode && !hd_ && mg_pre(src, fnv, def, prim, indexed, zbit, count, data, up_src, up_bytes, &mg_joined)) {
        g_stats_draws++;
        g_stats_tris += prim == 8u ? count / 2u : count / 3u;
        return;
    }
    if (__builtin_expect(hd_, 0)) g_se_now = 0;
    else if (__builtin_expect(dpl_draw_series > 0, 0)) g_se_now = se_pre(src, fnv, def, prim, indexed, zbit, count, data);   /* gxm69 (gxm/series.inc): 0 but for this draw */
    if (g_se_now < 0) { g_se_now = 0; g_stats_draws++; g_stats_tris += count / 3u; return; }   /* joined: no record of its own */
    XR(XR_PRE);
    rdraw_t *d = (rdraw_t *)se_begin(g_se_now, up_src ? up_off + up_bytes : qidx_off + qbytes);   /* gxm69: rq_begin, but for a VERIFY member */
    XR(XR_RING);
    /* cleared but for the 16 inputs (attr_new clears each one used) and the 4 textures (tex_request does) */
    memset(d, 0, offsetof(rdraw_t, attr));
    memset(&d->st, 0, sizeof *d - offsetof(rdraw_t, st));
    uint64_t tq_ = 0u;
    if (tim_) { tq_ = sceKernelGetProcessTimeWide(); g_tq[0] += (tq_ - tl_) * TSAMPLE; }   /* the attrs stage in three: the record */
    d->prog = p ? p->prog : 0; d->vsva = src->va;
    d->hd = (uint16_t)hd_;
    d->vsc_off = vsc_off; d->psc_off = psc_off; d->qidx_off = qidx_off;
    d->setup_rt = (uint8_t)srt; d->fnv = fnv; d->def = def; d->c_rec = c_rec;
    if (srt) d->at = atest_key() | zbit | flat_key();
    d->vsc_delta = (uint8_t)vdelta; d->vsc_lo = (uint16_t)v_lo; d->vsc_n = (uint16_t)v_n; d->vchk_off = vchk ? vchk_off : 0;
    d->vsc_tok_n = (uint8_t)tok_n; d->vsc_tok_off = tok_n ? tok_off : 0u;   /* gxm47 N14 */
    XR(XR_CLEAR);

    /* index range: indexed draws read the guest's 16-bit indices; the vertex range must cover them. Deferred
     * (g_defer_inputs, not for user-pointer draws, whose data is the caller's): the range and the converted
     * inputs are made on the render thread from the record's copy of the indices (resolve_inputs) - ~25 ms of
     * a city frame off the game's core */
    const uint16_t *idx = NULL;
    uint32_t first = indexed ? 0 : data, span = 0;
    d->defer = (uint8_t)(g_defer_inputs && (!xd3d_state.up_draw || up_src) && !idx_direct);
    d->indexed = (uint8_t)indexed;
    if (up_src) {                                  /* the caller's vertices, now (see up_draw_range) */
        memcpy((uint8_t *)d + up_off, up_src, up_bytes);
        d->up_off = up_off; d->up_first = up_first;
        g_up_def_draws++; g_up_def_bytes += up_bytes;
    }
    if (indexed) {
        idx = (const uint16_t *)guest_span(data, count * 2);
        if (!idx) { RLOG("indices at %08X not contiguous\n", data); DSKIP("indices"); }
    }
    if (d->defer) {
        first = indexed ? xd3d_state.index_base : data;
        span = count;                                  /* unindexed: count vertices from `first` */
        g_vmin = 0;
        d->first = first; d->vcount = count;
    } else if (indexed) {
        uint16_t top = 0, lo = 0xFFFF;
        for (uint32_t i = 0; i < count; ++i) { if (idx[i] > top) top = idx[i]; if (idx[i] < lo) lo = idx[i]; }
        g_vmin = count ? lo : 0;
        first = xd3d_state.index_base;
        span = (uint32_t)top + 1;
    } else {
        span = count;
        g_vmin = 0;
    }
    if (tim_) { uint64_t n_ = sceKernelGetProcessTimeWide(); g_tq[1] += (n_ - tq_) * TSAMPLE; tq_ = n_; }   /* the index range */
    XR(XR_COPY);
    const int late_ = dpl_rec_late && srt && d->defer && g_float4_all && xd3d_state.vaf;
    if (late_) rec_late_capture(src, d);         /* gxm/recside.inc: the inputs made on the render thread (bgra / odd stay 0, as for float4) */
    if ((!late_ || d->late == 2) && setup_attributes(src, first, span, &bgra, srt ? &odd : NULL, d) < 0) DSKIP("attrs2");   /* not committed: dropped */
    d->bgra = bgra; d->odd = odd;
    {   uint64_t ti_ = tim_ ? (sceKernelGetProcessTimeWide() - tq_) * TSAMPLE : 0u;
        g_tq[2] += ti_;                                                              /* the inputs */
        if (!d->defer) { g_tq_up += ti_; g_nodefer_draws++; if (xd3d_state.up_draw) g_up_draws++; }   /* converted here, not deferred */
    }
    XR(XR_INPUTS);
    TP(1);
    for (unsigned t = 0; t < 4; ++t) {               /* captured now; made on the render thread (g_defer_tex) */
        tex_request(t, &d->tex[t]);
        if (!g_defer_tex && !d->tex[t].rq_glr) bind_texture(t, &d->tex[t]);   /* gxm31b: a substituted stage binds on the render thread */
    }
    XR(XR_TEX);
    TP(2);
    state_capture(&d->st);
    if (__builtin_expect(dpl_glow_real != 0, 0) && (g_glr_rec || (d->tex[0].rq_glr | d->tex[1].rq_glr | d->tex[2].rq_glr | d->tex[3].rq_glr))) glr_half(&d->st);   /* gxm106 */
    const int lc_zb = g_zb_pre.applied;              /* gxm61: a decal-bias draw (full in gxm52) */
    if (g_zb_pre.applied) {                          /* gxm23 / gxm24 DECAL DEPTH BIAS (state_capture took it) */
        g_zb_pre.applied = 0;
        if (prim < 5) {                              /* D3DPT 1-4: points / lines take no polygon offset - all of it back */
            d->st.po = 0; d->st.pof = d->st.pou = 0.0f;
            d->st.dfunc = g_zb_pre.dfunc; d->st.dmask = g_zb_pre.dmask; d->st.dr[0] = g_zb_pre.dr[0]; d->st.dr[1] = g_zb_pre.dr[1];
        } else {
            const int dec = xd3d_state.po_units < 0.0f;
            g_zbias_draws++; g_zbias_last[0] = xd3d_state.po_factor; g_zbias_last[1] = xd3d_state.po_units;
            if (dec) g_zbias_dec++; else if (xd3d_state.po_units > 0.0f) g_zbias_tile++;
            /* the first 6 of each kind (R425 sampled only the front end's tiles): which draws are the decals - vs / ps,
             * depth func / write, blend, alpha test, the depth window (zclip) and range, what GXM got */
            static unsigned logged[2];
            if (logged[dec] < 6) {
                logged[dec]++;
                RLOG("depth bias draw (%s %u/6): vs %08X ps %08X prim %u n %u z%u%u f%03X blend %u %03X %03X alpha test %u %03X %u; "
                     "NV2A factor %g bias %g (enables %X, fill mode %X) -> GXM %ld %ld, depth range %.9g %.9g (offset %.3g), "
                     "zclip %d %.6f; func %03X write %d (DECAL DEPTH BIAS %d, units x%d slope x%d)\n",
                     dec ? "decal" : "tile", logged[dec], d->vsva, d->def, prim, count,
                     xd3d_state.z_enable, xd3d_state.z_write, xd3d_state.z_func, xd3d_state.alpha_blend, xd3d_state.src_blend,
                     xd3d_state.dst_blend, xd3d_state.alpha_test, xd3d_state.alpha_func, xd3d_state.alpha_ref,
                     (double)xd3d_state.po_factor, (double)xd3d_state.po_units, xd3d_state.po_enable, xd3d_state.fill_mode,
                     lroundf(d->st.pof), lroundf(d->st.pou), (double)d->st.dr[0], (double)d->st.dr[1],
                     (double)(0.5f * (d->st.dr[0] + d->st.dr[1]) - 0.5f * (g_zb_pre.dr[0] + g_zb_pre.dr[1])),
                     d->st.zclip, d->st.zclip > 0 ? (double)d->st.zc[0] : 0.0, d->st.dfunc, d->st.dmask, dpl_zbias,
                     1 << (2 * (dpl_zbias_u < 0 ? 0 : dpl_zbias_u > 5 ? 5 : dpl_zbias_u)),
                     dpl_zbias_f <= 0 ? 0 : 1 << (2 * ((dpl_zbias_f > 5 ? 5 : dpl_zbias_f) - 1)));
            }
        }
    }
    XR(XR_STATE);
    TP(3);

    /* uniforms: the vertex constants window, the combiner constants, fog colour, alpha test */
    int cb = src->c_base + 96, cn = src->c_count;
    if (cb < 0) cb = 0;
    if (cb + cn > 192) cn = 192 - cb;
    /* setup_rt: the uniforms' locations come with the program (setup_on_rt); both constant blocks are copied */
    if (p) { d->u_c = p->u_c; d->u_psc = p->u_psc; d->u_fog = p->u_fog; d->u_fogp = p->u_fogp; d->u_rect = p->u_rect; d->u_atest = p->u_atest; d->u_zc = p->u_zc;
             d->pidx = (uint16_t)(p - g_progs + 1); }                /* gxm58 B2 */
    else { d->u_c = d->u_psc = d->u_fog = d->u_fogp = d->u_rect = d->u_atest = d->u_zc = -1; d->pidx = 0; }
    d->c_n = c_rec;
    if (vdelta) {                                    /* the changed rows; vsccheck: the whole window as well */
        if (v_n) memcpy((uint8_t *)d + vsc_off, &xd3d_state.vsc[v_lo][0], (size_t)v_n * 16u);
        if (g_mg_mode && v_n) memcpy(&g_vsc_last[v_lo][0], &xd3d_state.vsc[v_lo][0], (size_t)v_n * 16u);   /* gxm/merge.inc */
#if DPL_N14
        if (vchk) xd3d_vsc_values((float *)((uint8_t *)d + vchk_off), 0, (unsigned)c_rec);   /* gxm47 N14: values (tokens evaluated) */
#else
        if (vchk) memcpy((uint8_t *)d + vchk_off, &xd3d_state.vsc[0][0], (size_t)c_rec * 16u);
#endif
    } else if (!p || p->u_c >= 0) memcpy((uint8_t *)d + vsc_off, &xd3d_state.vsc[0][0], (size_t)c_rec * 16u);   /* hardware slots 0..c_n (vs_trim) */
#if DPL_N14
    if (tok_n) {                                     /* gxm47 N14: the entries (the rows above hold their sentinels) */
        const unsigned got = xd3d_n14_span(tok_lo, tok_rows, (xd3d_vtok_t *)((uint8_t *)d + tok_off), tok_n);
        if (got != tok_n) {                          /* the same thread and state as the count: cannot differ */
            static unsigned told;
            if (told++ < 8) RLOG("[fail] n14: a record's token entries changed between the count and the copy (%u -> %u; vs %08X): %s\n",
                                 tok_n, got, src->va, got < tok_n ? "the missing ones dropped (their rows keep the sentinel)" : "the first ones kept");
            if (got < tok_n) d->vsc_tok_n = (uint8_t)got;
        }
    }
#endif
    int psc_mode = 0;                                /* gxm/recside.inc: the combiner block, or "the same as the last" */
    if (!p || p->u_psc >= 0) {
        if (dpl_psc_dedup && g_psc_last_ok && (dpl_rec_fast ? same_16n((const uint8_t *)g_psc_last, (const uint8_t *)xd3d_state.psc, (unsigned)sizeof g_psc_last)
                                                               : !memcmp(g_psc_last, xd3d_state.psc, sizeof g_psc_last))) { psc_mode = 2; g_psc_same++; }
        else { memcpy((uint8_t *)d + psc_off, &xd3d_state.psc[0][0], 18u * 16u); psc_mode = 1; g_psc_new++; }
    }
    d->psc_mode = (uint8_t)psc_mode;
    {
        uint32_t f = xd3d_state.fog_color;
        d->fog[0] = ((f >> 16) & 0xFF) / 255.0f; d->fog[1] = ((f >> 8) & 0xFF) / 255.0f; d->fog[2] = (f & 0xFF) / 255.0f; d->fog[3] = 1.0f;
        if (__builtin_expect((zbit & WET_BIT) != 0u, 0)) d->fog[3] = wet_fog3(zbit, src->va);   /* gxm94, gxm97 */
    }
    /* D3DRS_FOGENABLE 0x5C, FOGTABLEMODE 0x5D (0 NONE 1 EXP 2 EXP2 3 LINEAR), FOGSTART 0x5E, FOGEND 0x5F,
     * FOGDENSITY 0x60 (XDK 5849 numbering): xv_fogp = (mode, or 4 when off; start, end, density) */
    float fogp[4];
    {
        uint32_t on = xd3d_render_state(0x5C), fm = xd3d_render_state(0x5D), st = xd3d_render_state(0x5E),
                 en = xd3d_render_state(0x5F), de = xd3d_render_state(0x60);
        fogp[0] = on ? (float)(fm <= 3 ? fm : 0) : 4.0f;
        memcpy(&fogp[1], &st, 4); memcpy(&fogp[2], &en, 4); memcpy(&fogp[3], &de, 4);
        memcpy(d->fogp, fogp, sizeof fogp);
    }
    memcpy(d->rect, rect, sizeof d->rect);           /* setup_rt: made again by setup_on_rt */
    {
        uint32_t at = xd3d_alpha_test();
        d->atest[0] = (at & 0xFF) / 255.0f; d->atest[1] = (float)((at >> 8) & 7); d->atest[2] = (float)((at >> 16) & 1);
        d->atest[3] = __builtin_expect((zbit & WET_SNOW) != 0u, 0) ? snow_mul() : __builtin_expect((zbit & WET_MOVIE) == WET_MOVIE, 0) ? movie_mul(src->va) : __builtin_expect((zbit & CAR_BIT) != 0u, 0) ? car_mul() : 0.0f;   /* gxm110: the snow's colour goes down as the light goes up */
    }

    XR(XR_UNIF);
    TP(4);
    d->mode = mode; d->n = (GLsizei)n;
    if (prim == 8) {                                       /* QUADLIST: triangles from a rewritten list */
        d->dkind = 2;
        quad_indices((uint16_t *)((uint8_t *)d + qidx_off), idx, count / 4);
    } else if (indexed && !idx_direct) {
        d->dkind = 2;                                      /* drawn like the quad lists: from the record */
        if (lidx_ == 1) { d->lidx = 1; d->idx = idx; g_lidx_late++; g_lidx_bytes += count * 2u; }   /* gxm45: read on the render thread */
        else {
            memcpy((uint8_t *)d + qidx_off, idx, count * 2u);
            if (lidx_ == 2) { d->lidx = 2; d->idx = idx; }  /* gxm45 verify: compared on the render thread */
        }
    } else if (indexed) {
        d->dkind = 1; d->idx = idx;
    } else {
        d->dkind = 0;
    }
    XR(XR_IDX);
    const int lc_on = dpl_gxm_prof && (g_lc_seq++ & 4095u) < 1024u;   /* gxm61 LEAN CENSUS: a run of 1024 records a 4096 */
    if (lc_on && g_lc_last.ok) {
        int same4 = 1;
        for (unsigned t = 0; t < 4; ++t) {
            const rtex_t *a = &d->tex[t];
            const int never = a->rq_pal != NULL || a->rq_glr != 0, same = lc_tex_eq(a, &g_lc_last.tex[t]);
            g_lc_stages++;
            if (never) g_lc_never++; else if (same) g_lc_stage_same++;
            if (never || !same) same4 = 0;
        }
        const int sst = !memcmp(&d->st, &g_lc_last.st, sizeof d->st);
        const int sfx = !memcmp(d->fog, g_lc_last.fog, sizeof d->fog) && !memcmp(d->fogp, g_lc_last.fogp, sizeof d->fogp)
                     && !memcmp(d->rect, g_lc_last.rect, sizeof d->rect) && !memcmp(d->atest, g_lc_last.atest, sizeof d->atest);
        g_lc_n++; g_lc_tex4 += (unsigned)same4; g_lc_fx += (unsigned)sfx;
        if (lc_zb) g_lc_zb++; else g_lc_st += (unsigned)sst;
        if (same4 && sst && sfx && !lc_zb) g_lc_all++;
    }
    if (lc_on) li_record(d, g_lc_last.ok, lc_zb);     /* gxm65: the same record against the values seen before */
    if (lc_on) {                                     /* gxm61: this record becomes the last one. Copied BEFORE the commit: after it the
                                                        * render thread may write the record (bind_texture's result, setup_on_rt's rect) */
        memcpy(g_lc_last.tex, d->tex, sizeof d->tex); g_lc_last.st = d->st;
        memcpy(g_lc_last.fog, d->fog, sizeof d->fog); memcpy(g_lc_last.fogp, d->fogp, sizeof d->fogp);
        memcpy(g_lc_last.rect, d->rect, sizeof d->rect); memcpy(g_lc_last.atest, d->atest, sizeof d->atest);
        g_lc_last.ok = 1;
    } else g_lc_last.ok = 0;
    if (g_mg_mode && !hd_) mg_commit(d, prim, indexed, up_src ? up_off + up_bytes : qidx_off + qbytes, up_bytes, mg_joined);   /* gxm/merge.inc: held, or committed */
    else if (g_se_now) se_commit(d, prim, indexed);   /* gxm69: held open for the next draw, or committed */
    else rq_commit(exec_draw);
    if (vdelta) { xd3d_state.vsc_dirty_lo = 192; xd3d_state.vsc_dirty_hi = 0; g_vsc_full = 0; }   /* recorded: consumed */
    if (psc_mode == 1) { memcpy(g_psc_last, xd3d_state.psc, sizeof g_psc_last); g_psc_last_ok = 1; }   /* committed: the last block */
    XR(XR_COMMIT);
    if (xr_t) g_xr_n++;
    TP(5);
    g_stats_draws++;
    g_stats_tris += n / 3;
    if (tim_) g_stats_us += (sceKernelGetProcessTimeWide() - t0) * TSAMPLE;
    if (g_census_on) census_draw(NULL, indexed, prim, count, data);
    if (g_rlog > 0) {
        g_rlog--;
        log_draw(src, def, indexed, prim, count, data, first, bgra, fogp, cb, cn);
    }
}
#undef DSKIP

/* The render thread's own repack ring (resolve_inputs; the game's thread keeps g_repack for user-pointer draws):
 * parts rotate with the frames the render thread has finished */
static uint8_t *g_repack_rt;
static uint32_t g_repack_rt_used, g_repack_rt_frame = ~0u;
static uint64_t g_resolve_us;                /* resolve_inputs, render thread, since the last stats line */
static uint64_t g_resolve_tex_us;            /* the deferred textures (bind_texture), render thread */
static unsigned g_resolve_failed;
static unsigned g_resolve_drop, g_repack_full;   /* gxm27: deferred draws dropped, repack ring refusals (since the 5 s line) */
/* gxm55 RING OVERFLOW TO CDRAM (the sky / HUD blink: sitting 3 on R454 and E1 on R456; the coordinator's GO 11-25).
 * The vertex cache keeps the RAM heap near full by design (it walks only after an allocation fails, and what a walk frees
 * comes back GPU_FREE_FRAMES later). At the loop start's densest view, after a DRAW DISTANCE flip or on arrival, a few
 * hundred cache misses a frame were converted into this frame's 4 MB ring part, overflowed it, and their draws were
 * DROPPED for 5-6 frames - the sky and the HUD with them - while CDRAM had 46-59 MB free. Waiting is no answer: a part is
 * reused 5 frames on (the GPU and the render thread run up to 3 behind), and the heap comes back only as frames finish.
 * dpl_repack_cdram 1: a conversion the full part refuses goes to CDRAM instead - the same converted data in other memory
 * (EXACT), written by the CPU only (no read back: ring data has no cache entry, so BOUNDS DROP makes no box from it).
 * - chunks of RPO_CHUNK (or one conversion's size), bump-allocated, at most RPO_CAP a render-thread frame;
 * - a chunk is taken only while CDRAM keeps RPO_FLOOR free after it (textures, render targets and depth buffers keep
 *   their room; the vertex cache's own CDRAM fallback keeps the same floor);
 * - a frame's chunks go to gpu_free_later when the next render-thread frame starts (freed GPU_FREE_FRAMES on, the
 *   conversions' rule);
 * - xgl_cdram_lent (gxm/xgl_core.c) carries the bytes lent, so any other CDRAM allocation that fails meanwhile prints a
 *   [fail] line naming that total (a starved texture or target is never silent).
 * A draw is still dropped only when the floor, the cap or the allocation refuses: today's [fail] lines then, and the 5 s
 * line counts each kind. 0: today's behaviour (the A/B arm). The Port's menu row; initializer = the menu default 1. */
int dpl_repack_cdram = 1;
#define RPO_CHUNK (512u << 10)
#define RPO_CAP (8u << 20)
#define RPO_FLOOR (16u << 20)
#define RPO_MAXCH 64u
extern uint32_t xgl_cdram_lent;             /* gxm55, gxm/xgl_core.c: CDRAM lent to the ring overflow (its [fail] line) */
extern int xgl_cdram_self;                  /* gxm55: set while the overflow itself allocates (no [fail] for its own refusal); gxm58: its thread id */
static uint8_t *g_rpo_ch[RPO_MAXCH];
static uint32_t g_rpo_n, g_rpo_used, g_rpo_size, g_rpo_total, g_rpo_fr = ~0u;   /* this render frame's chunks */
static uint32_t g_rpo_lent[8], g_rpo_lent_fr[8];   /* bytes handed to gpu_free_later, by game frame (mod 8) */
static unsigned g_rpo_conv, g_rpo_frames, g_rpo_chunks, g_rpo_floor, g_rpo_cap, g_rpo_afail;   /* since the 5 s line */
static uint64_t g_rpo_bytes;
static void rpo_lent_update(void)
{
    uint32_t t = g_rpo_total;
    for (unsigned k = 0; k < 8u; ++k)
        if (g_rpo_lent[k] && g_frame - g_rpo_lent_fr[k] <= GPU_FREE_FRAMES) t += g_rpo_lent[k];
    xgl_cdram_lent = t;
}
/* the render thread starts frame fr: the last frame's chunks are freed GPU_FREE_FRAMES on */
static void rpo_frame(uint32_t fr)
{
    if (g_rpo_fr == fr) return;
    g_rpo_fr = fr;
    if (!g_rpo_n) { if (xgl_cdram_lent) rpo_lent_update(); return; }
    for (uint32_t i = 0; i < g_rpo_n; ++i) gpu_free_later(g_rpo_ch[i]);
    const unsigned s = g_frame & 7u;
    if (g_rpo_lent_fr[s] != g_frame) { g_rpo_lent[s] = 0; g_rpo_lent_fr[s] = g_frame; }
    g_rpo_lent[s] += g_rpo_total;
    g_rpo_n = g_rpo_used = g_rpo_size = g_rpo_total = 0;
    rpo_lent_update();
}
/* `bytes` (128-aligned) the full ring part refused: CDRAM, or NULL (the draw is dropped, counted by the caller) */
static float *rpo_alloc(uint32_t bytes)
{
    if (!dpl_repack_cdram) return NULL;
    if (g_rpo_n && g_rpo_used + bytes <= g_rpo_size) {
        float *p = (float *)(g_rpo_ch[g_rpo_n - 1] + g_rpo_used);
        g_rpo_used += bytes; g_rpo_conv++; g_rpo_bytes += bytes;
        return p;
    }
    uint32_t sz = bytes > RPO_CHUNK ? bytes : RPO_CHUNK;
    if (g_rpo_total + sz > RPO_CAP) sz = bytes;           /* the cap's last room: exactly this conversion */
    if (g_rpo_total + sz > RPO_CAP || g_rpo_n >= RPO_MAXCH) { g_rpo_cap++; return NULL; }
    if (vglMemFree(VGL_MEM_VRAM) < (size_t)sz + RPO_FLOOR) { g_rpo_floor++; return NULL; }
    xgl_cdram_self = (int)sceKernelGetThreadId();   /* gxm58 (Q27): this thread's own refusal only */
    uint8_t *c = (uint8_t *)vgl_alloc_locked(sz, VGL_MEM_VRAM);
    xgl_cdram_self = 0;
    if (!c) { g_rpo_afail++; return NULL; }
    if (!g_rpo_total) g_rpo_frames++;
    g_rpo_ch[g_rpo_n++] = c; g_rpo_size = sz; g_rpo_used = bytes; g_rpo_total += sz; g_rpo_chunks++;
    g_rpo_conv++; g_rpo_bytes += bytes;
    rpo_lent_update();
    return (float *)c;
}
static float *repack_alloc_rt(uint32_t bytes)
{
    uint32_t fr = __atomic_load_n(&g_rq_frames_done, __ATOMIC_RELAXED);
    if (!g_repack_rt && !(g_repack_rt = (uint8_t *)gpu_alloc(REPACK_PARTS * REPACK_PART))) return NULL;
    if (g_repack_rt_frame != fr) { g_repack_rt_frame = fr; g_repack_rt_used = 0; }
    rpo_frame(fr);                               /* gxm55: the last frame's overflow chunks freed GPU_FREE_FRAMES on */
    bytes = (bytes + 127u) & ~127u;
    if (g_repack_rt_used + bytes > REPACK_PART) {
        float *o = rpo_alloc(bytes);             /* gxm55 RING OVERFLOW TO CDRAM */
        if (o) return o;
        g_repack_full++;
        RONCE("[fail] render thread repack ring full (%u KB a frame): draws that need it are dropped (5 s line)\n", REPACK_PART >> 10);
        return NULL;
    }
    float *p = (float *)(g_repack_rt + (fr % REPACK_PARTS) * REPACK_PART + g_repack_rt_used);
    g_repack_rt_used += bytes;
    return p;
}
/* gxm51 BOUNDS DROP (option C, coordinator 11-22; Material's position map option_c_posmap_1122): on the render thread,
 * right after a draw's inputs are made, a draw whose vertex box - the position input's min / max over the vertex cache
 * entry the draw uses (one entry = one vertex buffer x index range, checked by the cache's own rule this frame) - lies
 * wholly outside the game frame, or wholly behind the eye, under the draw's own position transform (the program's chain
 * of SCALE / ROWCOMB ops on the constants the GPU gets, then GXM's viewport as the render sets it) is not drawn:
 * gxm/bounds_test.h's rule, the same code as Material's raster gate. Exact by construction: the test reads the vertex
 * data and constants the GPU would draw from.
 * Never dropped: draws to a target of ours (g_rt_cur), points / lines, programs not LINEAR in the map (skinned 317FD8,
 * extruding 3191B0, billboards ...; an unlisted one: a [fail] line once), packed-in-the-shader positions, boxes not
 * made (no cache entry and more than 64 vertices), wclip debug programs (the draw's own program's mode, g_bd_wc: rev 3).
 * Switch: int dpl_bounds_drop = 1 (0 off; 1 drop; 2 COUNT - tested and counted, drawn: the A/B arm). */
int dpl_bounds_drop = 1;
#include "gxm/bounds_test.h"
typedef struct { uint32_t vs; uint8_t pos_reg, nops; int op[3], slot[3]; } bd_map_t;
static const bd_map_t k_bd_map[] = {       /* Material's fd_posmap.h 526851e33b3b: the LINEAR programs */
    { 0x313CE0u, 0, 2, { BT_SCALE, BT_ROWCOMB }, { 104, 100 } },
    { 0x314840u, 0, 2, { BT_SCALE, BT_ROWCOMB }, { 104, 100 } },
    { 0x314BB8u, 0, 2, { BT_SCALE, BT_ROWCOMB }, { 104, 100 } },
    { 0x314FE0u, 0, 2, { BT_SCALE, BT_ROWCOMB }, { 104, 100 } },
    { 0x316488u, 0, 2, { BT_SCALE, BT_ROWCOMB }, { 104, 100 } },
    { 0x316B88u, 0, 2, { BT_SCALE, BT_ROWCOMB }, { 108, 104 } },
    { 0x319158u, 0, 0, { 0 }, { 0 } },
    { 0x3199D8u, 0, 3, { BT_SCALE, BT_ROWCOMB, BT_ROWCOMB }, { 100, 96, 80 } },
    { 0x319D80u, 0, 2, { BT_SCALE, BT_ROWCOMB }, { 100, 96 } },
    { 0x319E78u, 0, 1, { BT_ROWCOMB }, { 100 } },
    { 0x31A318u, 0, 1, { BT_ROWCOMB }, { 112 } },
    { 0x31A4E0u, 0, 2, { BT_SCALE, BT_ROWCOMB }, { 108, 100 } },
};
static const uint32_t k_bd_never[] = {     /* the map's NEVER programs */
    0x317FD8u, 0x318440u, 0x318C60u, 0x3191B0u, 0x3192F8u, 0x319780u, 0x3198C4u,
    0x317670u,                                /* gxm55: Material's posmap_317670_1125 (matrix palette + step displacement) */
};
#define BD_PROGS 1024u
_Static_assert(sizeof g_bd_wc == BD_PROGS, "g_bd_wc (gxm51 rev 3) is by GL program: BD_PROGS entries");
static uint8_t g_bd_cls[BD_PROGS];          /* by GL program: 0 not looked up, 1 not in the map, 2 NEVER, 3 + k: k_bd_map[k] */
enum { BD_TESTED, BD_OTHER_RT, BD_PRIM, BD_UNMAPPED, BD_NEVER, BD_PACKED, BD_NOBOX, BD_ROWS, BD_INSIDE, BD_BOXES, BD_VP, BD_N };
extern int xgl_vp_live;                     /* gxm53 rev 3, gxm/xgl_draw.c: the frame's latched viewport halves, 1 = exact
                                               (every build links the own GXM layer since R442) */
static unsigned g_bd_n[BD_N], g_bd_pl[6], g_bd_seq, g_bd_t_n;
static uint64_t g_bd_t_us;
/* gxm59 BOUNDS DROP SUB-SPLIT (profiler on only; research/gpu_bdsplit_1127): the 1-in-64 timed tests rotate what they time
 * (g_bd_tk): 0 the whole bd_test (the line's "test X us a draw", now from these), 1 the chain alone (bounds_chain_cols), 2
 * the drop test alone (bounds_drop_test), 3 an empty clock-read pair (the timer's own cost, to take off the others). Every
 * sample is ONE clock pair. Plus the draws reaching the chain and the draws dropped, by position-map class. */
static unsigned g_bd_tk = 4u;               /* the part the current sample times (0..3; 4 = none) */
static uint64_t g_bd_k_us[4]; static unsigned g_bd_k_n[4];
static unsigned g_bd_cn[16][2];             /* by k_bd_map class (0..14; 15 = beyond): [0] reached the chain, [1] dropped */
static uint32_t g_bd_failed[32];
static unsigned g_bd_nfailed;
#include "gxm/vcache2.inc"                  /* the vertex cache an entry a stream (dpl_vc_stream), the NEON index range */
#include "gxm/refbox.inc"                   /* gxm89 REFERENCED BOX: rb_resolve (resolve_inputs), rb_retest (bd_test), rb_report */
/* gxm51 rev 2: once a draw, at the top of exec_draw before anything can return. The switch is read HERE only (vc2_resolve
 * and the test read g_bd_on), and the entry flag is cleared whatever the switch says: a 0 -> nonzero flip in mid-draw or
 * between draws can never meet a g_bd_ok / g_bd_e an earlier draw left (rev 1 cleared it only while the switch was on).
 * Off path: one load and two byte stores a draw. */
static inline void bd_draw_begin(void)
{
    g_bd_on = (uint8_t)dpl_bounds_drop; g_bd_ok = 0;
    g_rb_on = g_bd_on ? (uint8_t)dpl_bd_refbox : 0u; g_rb_cur = NULL;   /* gxm89: REFERENCED BOX latched with it, its slot cleared */
}
/* gxm51: a box over n float4s (NEON min / max) */
static void bd_minmax(const float *v, uint32_t n, float box[2][4])
{
    float32x4_t lo = vld1q_f32(v), hi = lo;
    for (uint32_t i = 1; i < n; ++i) { const float32x4_t x = vld1q_f32(v + 4u * i); lo = vminq_f32(lo, x); hi = vmaxq_f32(hi, x); }
    vst1q_f32(box[0], lo); vst1q_f32(box[1], hi);
}
static unsigned bd_classify(uint32_t vs)
{
    for (unsigned k = 0; k < sizeof k_bd_map / sizeof k_bd_map[0]; ++k) if (k_bd_map[k].vs == vs) return 3u + k;
    for (unsigned k = 0; k < sizeof k_bd_never / sizeof k_bd_never[0]; ++k) if (k_bd_never[k] == vs) return 2u;
    unsigned i = 0;
    while (i < g_bd_nfailed && g_bd_failed[i] != vs) ++i;
    if (i == g_bd_nfailed && g_bd_nfailed < 32u) {
        g_bd_failed[g_bd_nfailed++] = vs;
        RLOG("[fail] bounds: vs %08X is not in the position map; its draws are kept (BOUNDS DROP)\n", vs);
    }
    return 1u;
}
/* 1: the draw is provably empty (dropped in mode 1, counted in mode 2) */
static int bd_test(const rdraw_t *d, const float *vc)
{
    g_bd_n[BD_TESTED]++;
    if (g_rt_cur) { g_bd_n[BD_OTHER_RT]++; return 0; }
    if (!xgl_vp_live) { g_bd_n[BD_VP]++; return 0; }   /* gxm53: the rule's halves are the GPU's only then (this frame's) */
    if ((d->mode != GL_TRIANGLES && d->mode != GL_TRIANGLE_STRIP && d->mode != GL_TRIANGLE_FAN)
        || !d->prog || d->prog >= BD_PROGS || g_bd_wc[d->prog]) { g_bd_n[BD_PRIM]++; return 0; }   /* rev 3: the draw's own wclip */
    unsigned cls = d->prog && d->prog < BD_PROGS ? g_bd_cls[d->prog] : 0u;   /* rev 2: program 0 is not one program */
    if (!cls) { cls = bd_classify(d->vsva); if (d->prog && d->prog < BD_PROGS) g_bd_cls[d->prog] = (uint8_t)cls; }
    if (cls == 1u) { g_bd_n[BD_UNMAPPED]++; return 0; }
    if (cls == 2u) { g_bd_n[BD_NEVER]++; return 0; }
    const bd_map_t *m = &k_bd_map[cls - 3u];
    if (((d->bgra | d->odd) >> m->pos_reg) & 0x10001u) { g_bd_n[BD_PACKED]++; return 0; }
    const rattr_t *pa = NULL; unsigned pi = 0;
    for (unsigned i = 0; i < d->nattr; ++i) if (d->attr[i].r == m->pos_reg) { pa = &d->attr[i]; pi = i; break; }
    float box[2][4];
    const vc2_ent *be = NULL; unsigned bj = 0;   /* gxm89: the entry the box came from (REFERENCED BOX), its plane */
    if (pa && pa->kind == 1) { memcpy(box[0], pa->v, 16); memcpy(box[1], pa->v, 16); }
    else if (pa && pa->kind == 2 && d->defer && g_bd_ok && pi < 16u && g_bd_e[pi]) {   /* rule 2: this draw's entry */
        vc2_ent *e = g_bd_e[pi];
        if (!e->box_ok || e->box_j != g_bd_j[pi]) {
            bd_minmax(e->buf + (size_t)g_bd_j[pi] * e->n * 4u, e->n, e->box);
            e->box_j = g_bd_j[pi]; e->box_ok = 1; g_bd_n[BD_BOXES]++;
        }
        memcpy(box, e->box, sizeof box);
        be = e; bj = g_bd_j[pi];
    } else if (pa && pa->kind == 2 && d->defer && pa->size > 0 && pa->size <= 64) {   /* not cached (a user-pointer copy):
                                                                                          its converted range directly */
        bd_minmax((const float *)pa->ptr + (size_t)pa->offset * 4u, (uint32_t)pa->size, box);
    } else { g_bd_n[BD_NOBOX]++; return 0; }
    float a[3][4], ab[3][4];
    const unsigned rows = d->vsc_delta ? 192u : d->c_rec > 0 ? (unsigned)d->c_rec : 0u;
    const uint64_t kt1 = g_bd_tk == 1u ? sceKernelGetProcessTimeWide() : 0;   /* gxm59: the chain timed alone */
    const int chain_ok = bounds_chain_cols((const float (*)[4])vc, rows, m->op, m->slot, m->nops, d->st.vp[0], d->st.vp[1], d->st.vp[2], d->st.vp[3], a, ab);
    if (kt1) { g_bd_k_us[1] += sceKernelGetProcessTimeWide() - kt1; g_bd_k_n[1]++; }
    if (!chain_ok) { g_bd_n[BD_ROWS]++; return 0; }
    const unsigned ci = cls - 3u < 15u ? cls - 3u : 15u;   /* gxm59 */
    if (dpl_gxm_prof) g_bd_cn[ci][0]++;
    const float c[4] = { (box[0][0] + box[1][0]) * 0.5f, (box[0][1] + box[1][1]) * 0.5f, (box[0][2] + box[1][2]) * 0.5f, (box[0][3] + box[1][3]) * 0.5f };
    /* the half extents rounded up past the box (c +- h covers min / max despite the halving's rounding) */
    float h[4];
    for (unsigned k = 0; k < 4; ++k) { const float u = box[1][k] - c[k], l = c[k] - box[0][k]; h[k] = (u > l ? u : l) * 1.0000002f; }
    const float ext[4] = { -1.0f, -1.0f, (float)g_tw + 1.0f, (float)g_th + 1.0f };
    const uint64_t kt2 = g_bd_tk == 2u ? sceKernelGetProcessTimeWide() : 0;   /* gxm59: the drop test timed alone */
    int r = bounds_drop_test(c, h, a, ab, ext);    /* gxm89: not const (the REFERENCED BOX below may drop it) */
    if (kt2) { g_bd_k_us[2] += sceKernelGetProcessTimeWide() - kt2; g_bd_k_n[2]++; }
    if (!r && be && g_rb_on) {                 /* gxm89 REFERENCED BOX: the box over the vertices the indices name (gxm/refbox.inc) */
        const int rr = rb_retest(d, pa, be, bj, a, ab, ext);
        if (rr && g_rb_on == 1) r = rr;          /* 2 = COUNT: counted there, drawn */
    }
    if (!r) { g_bd_n[BD_INSIDE]++; return 0; }
    if (dpl_gxm_prof) g_bd_cn[ci][1]++;
    g_bd_pl[r]++;
    return 1;
}
/* A deferred draw's vertex range and converted inputs (kind 4 -> 2), on the render thread just before it is
 * drawn: what setup_attributes and the index scan did on the game's thread (same vertex cache, same rules).
 * The guest buffers are read a moment later than the draw call - the NV2A, too, reads them after the call;
 * the render thread keeps up within a few records (it is idle most of a frame). 0: the draw can't be made. */
static inline __attribute__((always_inline)) int resolve_inputs(rdraw_t *d)   /* (gxm69: always inline, as it was in exec_draw) */
{
    if (!d->defer) return 1;
    const uint64_t t0 = dpl_gxm_prof ? sceKernelGetProcessTimeWide() : 0u;   /* gxm63 (B): read only by the profiler-on attrs line */
    RI_BEGIN(t0);                                  /* gxm_prof.inc: this stage's parts */
    vc2_mode_check();                              /* gxm/vcache2.inc: the cache the switch chose */
    uint32_t vmin = 0, span = d->vcount;
    if (d->indexed) {                              /* the record's copy of the indices (dkind 2); gxm45: the guest's when late */
        const uint16_t *ix = d->lidx == 1 ? (const uint16_t *)d->idx : (const uint16_t *)((uint8_t *)d + d->qidx_off);
        uint32_t cnt = (uint32_t)d->n;
        if (d->lidx == 2) {                        /* gxm45 verify: the guest's indices now against the call's copy */
            g_lidx_checked++;
            if (memcmp(d->idx, ix, (size_t)cnt * 2u)) {
                uint32_t k = 0;
                while (k < cnt && ((const uint16_t *)d->idx)[k] == ix[k]) ++k;
                if (g_lidx_diff++ < 16)
                    RLOG("[fail] late indices (verify): a draw's %u indices changed between the call and the render thread (first at %u: %u -> %u; vs %08X)\n",
                         cnt, k, k < cnt ? ix[k] : 0u, k < cnt ? ((const uint16_t *)d->idx)[k] : 0u, d->vsva);
            }
        }
        uint16_t top = 0, lo = 0xFFFF;
        const int mhit = dpl_k0memo && k0m_range(ix, cnt, d->first, &lo, &top);   /* gxm88 K0 DRAW MEMO (gxm/k0memo.inc): a memo hit's range */
        if (g_rb_on) rb_resolve(ix, cnt, d->first, mhit, &lo, &top);   /* gxm89 REFERENCED BOX: the scan with its copy compared */
        else if (!mhit) idx_range(ix, cnt, &lo, &top);   /* NEON, 8 at a time (gxm/vcache2.inc) */
        vmin = cnt ? lo : 0;
        span = (uint32_t)top + 1;
    }
    SP(SP_SCAN);                                   /* gxm62: the mode check + (indexed) the index scan */
    RI_T(RI_SCAN);
    if (dpl_vc_stream) {                           /* one cache entry a stream (gxm/vcache2.inc) */
        const int ok2 = vc2_resolve(d, vmin, span);
        RI_T(RI_CACHE);
        if (!ok2) { g_resolve_drop++; if (g_resolve_failed++ < 8) RLOG("[fail] render thread: a deferred draw's inputs could not be made (dropped)\n"); }
        if (t0) g_resolve_us += sceKernelGetProcessTimeWide() - t0;   /* gxm63 */
        return ok2;
    }
    uint32_t memo[4][4] = {{0}};
    int ok = 1;
    for (unsigned i = 0; i < d->nattr; ++i) {
        rattr_t *at = &d->attr[i];
        if (at->kind != 4) continue;
        uint32_t stride = (uint32_t)at->stride, vm = vmin < span ? vmin : 0, n = span > vm ? span - vm : 1;
        uint32_t a = at->gaddr + (d->first + vm) * stride;
        const int upc = d->up_off && at->stream == 0;   /* a user-pointer draw's copy: read there, never cached by address */
        const uint8_t *host = upc ? (d->first + vm >= d->up_first ? (const uint8_t *)d + d->up_off + (d->first + vm - d->up_first) * stride : NULL)
                                  : (const uint8_t *)guest_span(a, n * stride);
        g_ri_attrs++; g_ri_verts += n;
        float *dst = host && !upc ? vcache_get(a + at->offset, at->gfmt, stride, n, host, at->offset, memo[at->stream & 3], rt_frame()) : NULL;
        if (!dst && host && (dst = repack_alloc_rt(n * 16u))) repack_attr(at->gfmt, host + at->offset, stride, n, dst);
        if (!dst) { ok = 0; break; }
        at->kind = 2;
        at->ptr = (uint8_t *)dst - vm * 16u;      /* indices still count from `first` */
        at->offset = vm; at->size = (GLint)n;      /* the converted range (garbcheck) */
    }
    RI_T(RI_CACHE);                                /* span + cache + conversions (one timer: the same for both caches) */
    if (!ok) { g_resolve_drop++; if (g_resolve_failed++ < 8) RLOG("[fail] render thread: a deferred draw's inputs could not be made (dropped)\n"); }
    if (t0) g_resolve_us += sceKernelGetProcessTimeWide() - t0;   /* gxm63 */
    return ok;
}

/* The decomp session's timed copies (dpl/decomp/dpl_ticksplit_hle.c, dpl_rendersplit_hle.c): per function its
 * inclusive total and calls, and per call site time, count and name. Printed every 5 s (split_report). */
#define SPLIT_DECL(p) extern uint64_t dpl_##p##_total_us __attribute__((weak)), dpl_##p##_us[] __attribute__((weak)); \
    extern uint32_t dpl_##p##_calls __attribute__((weak)), dpl_##p##_n[] __attribute__((weak)); \
    extern const char *const dpl_##p##_names[] __attribute__((weak)); extern const unsigned dpl_##p##_sites __attribute__((weak));
SPLIT_DECL(t53ce0) SPLIT_DECL(t51370) SPLIT_DECL(t8fe00) SPLIT_DECL(t22b850)
SPLIT_DECL(t44930) SPLIT_DECL(t427f0) SPLIT_DECL(t7b660) SPLIT_DECL(t8cfa0)   /* decomp section 28: one level down */
SPLIT_DECL(t22af40) SPLIT_DECL(t151dc0)   /* the frame update's slots 2 / 3: the LOD budget and the 0x151DC0 subsystem (r148) */
SPLIT_DECL(tupd14)   /* gxm43 (R447): the CHARACTER UPDATE SPLIT, DplUpd14AC60's 40 sites (dpl_recchain_sub151probe_hle.c, dpl_upd14_split) */
SPLIT_DECL(trec_24a854) SPLIT_DECL(trec_24d0af) SPLIT_DECL(trec_25e080)   /* section 29 */
SPLIT_DECL(trec_25e200) SPLIT_DECL(trec_25ccd0) SPLIT_DECL(trec_269ee0)
SPLIT_DECL(tmat_222b90) SPLIT_DECL(tmat_202300) SPLIT_DECL(tmat_1fe6c0) SPLIT_DECL(tmat_4dd40) SPLIT_DECL(tmat_1aa2d0)   /* r226: the partner tick (material tick3) */   /* the entity update (P3) and the step 0x202300 (r201 probes) */
SPLIT_DECL(tv_24afcb) SPLIT_DECL(tv_2559f5) SPLIT_DECL(tv_24aa2f)   /* sort + passes + draws (decomp) */
SPLIT_DECL(tv_2519c0) SPLIT_DECL(tv_c4) SPLIT_DECL(tv_2502a0) SPLIT_DECL(tv_251130) SPLIT_DECL(tv_250f80) SPLIT_DECL(tv_2513c0) SPLIT_DECL(tv_2506b0) SPLIT_DECL(tv_cull)
SPLIT_DECL(tveh_18aa00) SPLIT_DECL(tveh_189b50) SPLIT_DECL(tveh_18a710) SPLIT_DECL(tveh_136710)   /* decomp section 21 */
SPLIT_DECL(tveh_18a1c0)   /* r203: the typed part draw's sites (desc, matrix, mat cache, light sample, draw vcall, flush vcall, ring matrix, ring cache) */
SPLIT_DECL(trec_25f630) SPLIT_DECL(trec_25d8e0) SPLIT_DECL(trec_25e570) SPLIT_DECL(trec_25e500) SPLIT_DECL(trec_25e3e0)
SPLIT_DECL(tcull_250f80) SPLIT_DECL(tcull_251130) SPLIT_DECL(tcull_par)   /* r221: recchain 6, the batch cull's sites (CULL SPLIT) */
SPLIT_DECL(tradd_260060) SPLIT_DECL(tradd_25f630) SPLIT_DECL(tradd_25f400) SPLIT_DECL(tradd_25d8e0) SPLIT_DECL(tradd_25e670)
SPLIT_DECL(tradd_25e570) SPLIT_DECL(tradd_25e500) SPLIT_DECL(tradd_269ee0) SPLIT_DECL(tradd_25e3e0) SPLIT_DECL(tradd_25ce70)   /* r235: recchain 7, the record add's sites (RECORD SPLIT) */
SPLIT_DECL(tparams) SPLIT_DECL(tparams2)   /* decomp section 50: the shader parameter draws' setters (dpl_params_split, the menu's timers) */
SPLIT_DECL(s3_be6a0) SPLIT_DECL(s3_1c9c80) SPLIT_DECL(s3_1c9d50)   /* M6 (11-16): slot 3's traversal 0xBE6A0 -> 0x1C9C80 / 0x1C9D50 (dpl_slot3split_hle.c) */
SPLIT_DECL(fxlist) SPLIT_DECL(sky)   /* M6 (11-16): the FX list 0x11EAB0 (dpl_fxsplit_hle.c), the sky 0x1A3BB0 (dpl_skysplit_hle.c); all DECOMP TIMERS */
#define SPLIT_ARGS(p) #p, &dpl_##p##_total_us, &dpl_##p##_calls, dpl_##p##_us, dpl_##p##_n, dpl_##p##_names, &dpl_##p##_sites
/* one function: ms a frame, calls a frame, its own time (total minus its call sites), the six costliest sites */
/* the decomp's per-(site, target) tables of the timed copies' indirect calls (section 28): the 8 pairs that took the
 * most time since the last report. Entries never move once made, so a snapshot per index gives the deltas. */
typedef struct { uint32_t site, target; uint64_t us; uint32_t n; } dpl_vt_rec;
extern dpl_vt_rec dpl_tick_split_vt[] __attribute__((weak)), dpl_render_split_vt[] __attribute__((weak));
extern uint32_t dpl_tick_split_vt_lost __attribute__((weak)), dpl_render_split_vt_lost __attribute__((weak));
extern dpl_vt_rec dpl_veh_split_vt[] __attribute__((weak)), dpl_rec_split_vt[] __attribute__((weak));
extern uint32_t dpl_veh_split_vt_lost __attribute__((weak)), dpl_rec_split_vt_lost __attribute__((weak));
extern dpl_vt_rec dpl_mat_split_vt[] __attribute__((weak)); extern uint32_t dpl_mat_split_vt_lost __attribute__((weak));
extern dpl_vt_rec dpl_slot3_split_vt[] __attribute__((weak)); extern uint32_t dpl_slot3_split_vt_lost __attribute__((weak));   /* M6 (11-16): slot 3's indirect sites */
static void vt_report(const char *what, const dpl_vt_rec *t, const uint32_t *lost, uint64_t *last_us, uint32_t *last_n, double fr)
{
    enum { VT = 512 };
    if (!t || fr <= 0) return;
    uint64_t d_us[VT]; uint32_t d_n[VT];
    for (unsigned i = 0; i < VT; ++i) {
        uint64_t u = t[i].us; uint32_t n = t[i].n;
        d_us[i] = u - last_us[i]; d_n[i] = n - last_n[i]; last_us[i] = u; last_n[i] = n;
    }
    char line[1100];
    unsigned o = (unsigned)snprintf(line, sizeof line, "  vcalls %s (site -> target: ms a frame (calls)%s):", what,
                                    lost && *lost ? ", table full: pairs lost" : "");
    int any = 0;
    for (unsigned k = 0; k < 8 && o + 64 < sizeof line; ++k) {
        unsigned best = VT;
        for (unsigned i = 0; i < VT; ++i) if (t[i].site && d_us[i] && (best == VT || d_us[i] > d_us[best])) best = i;
        if (best == VT) break;
        o += (unsigned)snprintf(line + o, sizeof line - o, " | %08X -> %08X %.2f (%.1f)", t[best].site, t[best].target,
                                (double)d_us[best] / 1000.0 / fr, (double)d_n[best] / fr);
        d_us[best] = 0; any = 1;
    }
    if (any) RLOG("%s\n", line);
}
/* rtrig.txt vtdump=1: every (site, target) pair of those tables, cumulative since the timers started, into
 * ux0:data/DPLVita/vtdump.txt (the 5 s line shows only each table's top 8) - for the decomp sessions' rankings */
static void vt_dump_file(void)
{
    SceUID fd = sceIoOpen("ux0:data/DPLVita/vtdump.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) { RLOG("vtdump: can't write vtdump.txt (0x%08X)\n", (unsigned)fd); return; }
    char line[160];
    int n = snprintf(line, sizeof line, "# frame %u, %u frames drawn: table site target us calls us_a_call (cumulative)\n",
                     g_frame, (unsigned)g_rq_frames_done);
    sceIoWrite(fd, line, (SceSize)n);
    const struct { const char *nm; const dpl_vt_rec *t; } tabs[5] = {
        { "tick", dpl_tick_split_vt }, { "render", dpl_render_split_vt }, { "vehicles", dpl_veh_split_vt },
        { "records", dpl_rec_split_vt }, { "entities", dpl_mat_split_vt } };
    unsigned rows = 0;
    for (unsigned k = 0; k < 5; ++k) {
        if (!tabs[k].t) continue;
        for (unsigned i = 0; i < 512; ++i) {             /* each table's dpl_*_split_VT */
            const dpl_vt_rec *r = &tabs[k].t[i];
            if (!r->site || !r->n) continue;
            n = snprintf(line, sizeof line, "%s %08X %08X %llu %u %.2f\n", tabs[k].nm, r->site, r->target,
                         (unsigned long long)r->us, r->n, (double)r->us / (double)r->n);
            sceIoWrite(fd, line, (SceSize)n);
            rows++;
        }
    }
    sceIoClose(fd);
    RLOG("vtdump: %u pairs written to ux0:data/DPLVita/vtdump.txt (frame %u)\n", rows, g_frame);
}
/* rtrig.txt vtdump=1 also writes every site of every split table for that 5 s period to ux0:data/DPLVita/splitdump.txt
 * (r213, for the decomp's rankings: the 5 s line shows only the top 6): opened before the first split line, closed
 * after the last */
static SceUID g_split_fd = -1;
static void split_report(const char *what, uint64_t *tot, uint32_t *calls, uint64_t *us, uint32_t *n, const char *const *names,
                         const unsigned *sites, double fr)
{
    if (!tot || !calls || !us || !n || !names || !sites || !*calls || fr <= 0) return;
    unsigned ns = *sites;
    if (g_split_fd >= 0) {
        char dl[200];
        int k = snprintf(dl, sizeof dl, "%s total %llu calls %u frames %.1f\n", what, (unsigned long long)*tot, *calls, fr);
        sceIoWrite(g_split_fd, dl, (SceSize)k);
        for (unsigned i = 0; i < ns; ++i) {
            k = snprintf(dl, sizeof dl, "%s %u %s %llu %u\n", what, i, names[i], (unsigned long long)us[i], n[i]);
            sceIoWrite(g_split_fd, dl, (SceSize)k);
        }
    }
    uint64_t sum = 0;
    for (unsigned i = 0; i < ns; ++i) sum += us[i];
    char line[1100];
    unsigned o = (unsigned)snprintf(line, sizeof line, "  split %s: %.2f ms a frame, %.1f calls a frame, own %.2f ms:", what,
                                    (double)*tot / 1000.0 / fr, (double)*calls / fr, (double)(*tot > sum ? *tot - sum : 0) / 1000.0 / fr);
    uint8_t done[256] = {0};
    for (unsigned k = 0; k < 6 && o + 96 < sizeof line; ++k) {
        unsigned best = ns;
        for (unsigned i = 0; i < ns && i < 256; ++i) if (!done[i] && (best == ns || us[i] > us[best])) best = i;
        if (best == ns || !us[best]) break;
        done[best] = 1;
        o += (unsigned)snprintf(line + o, sizeof line - o, " | %s %.2f (%.1f)", names[best], (double)us[best] / 1000.0 / fr, (double)n[best] / fr);
    }
    RLOG("%s\n", line);
    *tot = 0; *calls = 0;
    memset(us, 0, ns * sizeof *us); memset(n, 0, ns * sizeof *n);
}
/* gxm44 (R447B, tupd14 only): EVERY site that ran in the block, in site (address) order, no sort and no top-6 cut:
 *   "  split <what> (F frames, C calls, K of N sites run): X ms a frame, Y calls a frame, own Z ms; sites = ms a frame
 *    (calls in the block, us a call): | NAME 0.123 (4, 30.5) | ..."
 * then "  split <what> (cont.): | ..." lines when one passes ~900 bytes (the log takes long lines; this keeps each one
 * readable). A site whose entry can't fit even on an empty line is counted, and the last line ends with
 * " sites not printed: k". Same guard as split_report (nothing at 0 calls); reads and resets the same way. */
static void split_report_all(const char *what, uint64_t *tot, uint32_t *calls, uint64_t *us, uint32_t *n, const char *const *names,
                             const unsigned *sites, double fr)
{
    if (!tot || !calls || !us || !n || !names || !sites || !*calls || fr <= 0) return;
    const unsigned ns = *sites;
    uint64_t sum = 0;
    unsigned run = 0;
    for (unsigned i = 0; i < ns; ++i) { sum += us[i]; if (n[i]) run++; }
    char line[1100];
    unsigned o = (unsigned)snprintf(line, sizeof line, "  split %s (%.0f frames, %u calls, %u of %u sites run): %.2f ms a frame, "
                                    "%.1f calls a frame, own %.2f ms; sites = ms a frame (calls in the block, us a call):", what, fr,
                                    *calls, run, ns, (double)*tot / 1000.0 / fr, (double)*calls / fr,
                                    (double)(*tot > sum ? *tot - sum : 0) / 1000.0 / fr);
    if (o >= sizeof line) o = sizeof line - 1;
    unsigned dropped = 0;
    for (unsigned i = 0; i < ns; ++i) {
        if (!n[i]) continue;
        char e[160];
        const int k = snprintf(e, sizeof e, " | %s %.3f (%u, %.1f)", names[i], (double)us[i] / 1000.0 / fr, n[i],
                               (double)us[i] / (double)n[i]);
        if (k <= 0 || k >= (int)sizeof e) { dropped++; continue; }
        if (o > 900u || o + (unsigned)k >= sizeof line) {
            RLOG("%s\n", line);
            o = (unsigned)snprintf(line, sizeof line, "  split %s (cont.):", what);
        }
        memcpy(line + o, e, (size_t)k + 1u);
        o += (unsigned)k;
    }
    if (dropped) RLOG("%s sites not printed: %u\n", line, dropped);
    else RLOG("%s\n", line);
    *tot = 0; *calls = 0;
    memset(us, 0, ns * sizeof *us); memset(n, 0, ns * sizeof *n);
}

static int garbage_f(float v) { return v != v || v > 1.0e7f || v < -1.0e7f; }
static void garb_check(const rdraw_t *d, const float *c)
{
    if (d->u_c >= 0) {
        for (int i = 0; i < d->c_n * 4; ++i)
            if (garbage_f(c[i])) {
                if (g_garb_logged++ < 60) RLOG("[garbage] vs %08X: vertex constant slot %d.%c = %g (%d uploaded, frame %u, %u vertices drawn)\n",
                                               d->vsva, i / 4, "xyzw"[i & 3], (double)c[i], d->c_n, g_frame, (unsigned)d->n);
                break;
            }
    }
    for (unsigned k = 0; k < d->nattr; ++k) {
        const rattr_t *a = &d->attr[k];
        if (a->kind != 2 || a->r != 0 || a->size <= 0) continue;
        const float *v = (const float *)((const uint8_t *)a->ptr + a->offset * 16u);
        for (int i = 0; i < a->size * 4; ++i)
            if (garbage_f(v[i])) {
                if (g_garb_logged++ < 60) RLOG("[garbage] vs %08X: input v0 vertex %u.%c = %g (of %d converted, frame %u)\n",
                                               d->vsva, a->offset + (unsigned)(i / 4), "xyzw"[i & 3], (double)v[i], a->size, g_frame);
                break;
            }
    }
}

/* setup_rt: the draw's program, chosen here on the render thread from the record - xd3d_r_draw's key, and the
 * texture stages' bits (stage_swap / stage_cube / stage_linear) from the formats tex_request captured. Before
 * bind_texture, which replaces the requests. 0: no program (the draw is dropped, as DSKIP("program") did). */
static int setup_on_rt(rdraw_t *d)
{
    uint32_t swap = 0;
    for (unsigned t = 0; t < 4; ++t) {
        const rtex_t *o = &d->tex[t];
        if (!o->rq_h) continue;
        if (o->rq_glr && o->rq_glr != GLR_BB) continue;   /* gxm31: a target of ours (linear, not transposed) */
        SceGxmTextureFormat gf; int bpp, linear, dxt;
        if (xbox_to_gxm(X_FMT_FORMAT(o->rq_format), &gf, &bpp, &linear, &dxt) < 0) continue;
        if (!linear && !dxt) swap |= 1u << t;
        if ((o->rq_format & X_FMT_CUBEMAP) && dxt && g_cubemode != 2) swap |= 0x100u << t;
        if (linear) {
            swap |= 0x10u << t;
            d->rect[t * 4 + 0] = 1.0f / (float)((o->rq_size & 0xFFF) + 1);
            d->rect[t * 4 + 1] = 1.0f / (float)(((o->rq_size >> 12) & 0xFFF) + 1);
        }
    }
    SP(SP_KEY);                                            /* gxm62: the texture key loop */
    program_t *p = program_for(d->fnv, d->def, d->bgra, swap, d->odd, d->at);
    SP(SP_LOOKUP);                                         /* gxm62: program_for */
    if (!p) { g_setup_rt_failed++; g_fs[0]++; return 0; }
    d->swap_rt = swap;                                     /* gxm46 (atest_elide) */
    d->prog = p->prog;
    d->u_c = p->u_c; d->u_psc = p->u_psc; d->u_fog = p->u_fog; d->u_fogp = p->u_fogp; d->u_rect = p->u_rect; d->u_atest = p->u_atest; d->u_zc = p->u_zc;
    d->pidx = (uint16_t)(p - g_progs + 1);                 /* gxm58 B2: the program's own map (R2) */
    if (d->vsc_delta || p->c_n <= d->c_rec) d->c_n = p->c_n;   /* vscdelta: the render thread's copy has all 192 */
    else if (g_setup_rt_trunc++ < 8)                  /* a program of this source keeps more than the record has */
        RLOG("setup_rt: vs %08X keeps %d constants, the record has %d (the rest left as they were)\n", d->vsva, p->c_n, d->c_rec);
    return 1;
}

/* gxm46 N15 ALPHA-TEST ELISION (research plan; dpl/gxm_stage/rt_ideas_1117/PLAN.txt). A fragment program that holds a
 * `discard` costs the SGX early depth and hidden-surface removal for the whole draw (atest_key's note), and about half the
 * game's draws keep an alpha test on, many of them on textures that can't fail it: opaque DXT1 walls under "alpha > 1/255".
 * A draw is built with its program's no-test variant (atest key 0, the program_for / ps_alpha_test path that alpha test
 * off uses) only when the test can't fail anywhere on it, so the picture is the same:
 *  - test GREATER or GEQUAL (key 5 / 7), the program chosen here (setup_rt);
 *  - the pixel shader's alpha is a product of at most two of: t0.a, v0.a, 1 (its translation's "stage N alpha" lines: the
 *    last one writing r0, or none = r0.a's start value t0.a; "final alpha: r0.a"; no scale, sum or other mapping);
 *  - v0.a, when used, is one vertex constant: the vertex program's only oD0.w write is "mov oD0.w, c[N].x" (its translation's
 *    comment lines), read from the render thread's constant copy (vscdelta), clamped to [0, 1], less 1/255 (colour
 *    precision);
 *  - t0.a, when used: stage 0 bound to a copy of ours (not the fallback, a movie, a cube map or a target), addressed
 *    REPEAT / MIRROR / CLAMP (no border colour), and the minimum alpha over all its guest texels (tex_min_alpha: DXT1 /
 *    DXT2-3 / DXT4-5 / A8R8G8B8 swizzled or linear; every mip level and padding byte included; any other format: 0);
 *  - that product >= ref + 2/255.
 * Switch: int dpl_atest_elide = 0 (0 off; 1 on; 2 count only: decided and counted, every draw keeps its test). rtrig aelide=.
 * While the variant compiles (program_for returns NULL) the draw keeps its test. */
int dpl_atest_elide = 0;
enum { AE_CHECKED, AE_ELIDED, AE_PENDING, AE_PS, AE_VS, AE_TEX, AE_LOW, AE_N };
static unsigned g_ae_n[AE_N];                  /* the render thread's, per 5 s */
/* gxm48: the elision's own cost on the render thread, per 5 s - texture scans (tex_min_alpha, every one timed: once a copy)
 * and the checks (1 in 32 timed, their scans included) */
static uint64_t g_ae_scan_us, g_ae_scan_bytes, g_ae_chk_us;
static unsigned g_ae_scans, g_ae_chk_t, g_ae_tick;
static unsigned g_ae_logged;
/* a translation's alpha: -1 can't tell, else bit 0 t0.a, bit 1 v0.a (the factors of the product); per ps def / vs fnv */
static int ae_factor(const char *f, const char *e)
{
    static const char *const sfx[] = { "<signed_identity>", "<unsigned_identity>", "" };
    static const char *const nm[] = { "t0.a", "v0.a", "zero.a<unsigned_invert>" };
    for (unsigned i = 0; i < 3; ++i) {
        const size_t ln = strlen(nm[i]);
        if ((size_t)(e - f) < ln || strncmp(f, nm[i], ln)) continue;
        for (unsigned k = 0; k < (i == 2 ? 1u : 3u); ++k) {
            const char *s = i == 2 ? "" : sfx[k];
            if ((size_t)(e - f) == ln + strlen(s) && !strncmp(f + ln, s, strlen(s))) return i == 0 ? 1 : i == 1 ? 2 : 0;
        }
    }
    return -1;
}
static int ae_ps_kind(const dpl_ps_source *ps)
{
    if (!ps || !ps->src || !strstr(ps->src, "//    final alpha: r0.a\n") || !strstr(ps->src, "xv_atest")) return -1;
    const char *last = NULL, *last_line = NULL;    /* the last stage alpha line that writes r0 */
    const char *t0w = NULL, *v0w = NULL;           /* the first stage lines whose alpha writes t0 / v0 */
    for (const char *s = ps->src; (s = strstr(s, "//    stage ")) != NULL; s += 12) {
        const char *a = strstr(s, " alpha: "), *nl = strchr(s, '\n');
        if (!a || !nl || a > nl) continue;
        a += 8;
        for (const char *q = a; q && q < nl; ) {   /* parts "x = ...; y = ..." */
            if (!strncmp(q, "r0 = ", 5)) { last = q + 5; last_line = s; }
            if (!strncmp(q, "t0 = ", 5) && !t0w) t0w = s;
            if (!strncmp(q, "v0 = ", 5) && !v0w) v0w = s;
            const char *sc = strstr(q, "; ");
            q = sc && sc < nl ? sc + 2 : NULL;
        }
    }
    if (!last) return (ps->textures & 1u) ? 1 : -1;   /* none: r0.a starts as t0.a (the texture's, whatever t0 becomes) */
    const char *nl = strchr(last, '\n'), *sc = strstr(last, "; ");
    const char *e = sc && sc < nl ? sc : nl;
    if (!e) return -1;
    while (e > last && e[-1] == ' ') --e;
    const char *m = strstr(last, " * ");
    int k = 0;
    if (!m || m >= e) k = ae_factor(last, e);
    else {
        const int f1 = ae_factor(last, m), f2 = ae_factor(m + 3, e);
        if (f1 < 0 || f2 < 0 || (f1 & f2)) return -1;   /* t0.a * t0.a: not handled */
        k = f1 | f2;
    }
    if (k < 0 || ((k & 1) && !(ps->textures & 1u))) return -1;
    /* a factor an earlier stage rewrote is no longer the texture's / the vertex colour's (same-stage writes come after) */
    if (((k & 1) && t0w && t0w < last_line) || ((k & 2) && v0w && v0w < last_line)) return -1;
    return k;
}
static int ae_vs_row(const dpl_vs_source *vs)
{
    if (!vs || !vs->src) return -1;
    int row = -1, writes = 0;
    for (const char *s = vs->src; (s = strstr(s, "    // [")) != NULL; ++s) {
        const char *nl = strchr(s, '\n');
        if (!nl) break;
        for (const char *q = strchr(s, ']'); q && q < nl; ) {   /* "op dest, src | op dest, src" */
            while (*q == ']' || *q == ' ' || *q == '|') ++q;
            const char *sp = strchr(q, ' ');
            if (!sp || sp >= nl) break;
            const char *dst = sp + 1, *cm = strchr(dst, ',');
            const char *bar = strstr(q, " | ");
            if (cm && cm < nl && (!bar || cm < bar) && !strncmp(dst, "oD0", 3)) {
                const char *dot = dst + 3;
                int w = *dot != '.';                   /* oD0 alone: all four */
                if (*dot == '.') for (const char *c = dot + 1; c < cm; ++c) if (*c == 'w') w = 1;
                if (w) {
                    writes++;
                    int n = 0, dg = 0;
                    const char *r = q + 13;
                    if (!strncmp(q, "mov oD0.w, c[", 13)) while (*r >= '0' && *r <= '9' && dg < 3) { n = n * 10 + (*r++ - '0'); dg++; }
                    if (dg && !strncmp(r, "].x", 3) && (r[3] == '\n' || r[3] == ' ' || r[3] == '\r') && n < 192) row = n;
                    else row = -2;
                }
            }
            q = bar && bar < nl ? bar + 3 : NULL;
        }
    }
    return writes == 1 && row >= 0 ? row : -1;
}
static int ae_cached(uint32_t key, int ps)
{
    enum { AEC = 512 };
    static struct { uint32_t key; int16_t v; uint8_t used, ps; } c[AEC];
    unsigned h = (key * 2654435761u ^ (unsigned)ps) % AEC;
    for (unsigned k = 0; k < AEC; ++k, h = (h + 1) % AEC) {
        if (c[h].used && c[h].key == key && c[h].ps == (uint8_t)ps) return c[h].v;
        if (!c[h].used) {
            const int v = ps ? ae_ps_kind(ps_source(key)) : ae_vs_row(vs_source(key));
            c[h].used = 1; c[h].key = key; c[h].ps = (uint8_t)ps; c[h].v = (int16_t)v;
            return v;
        }
    }
    return -1;
}
static int xbox_to_gxm(uint32_t f, SceGxmTextureFormat *g, int *bpp, int *linear, int *dxt);
static uint32_t tex_span(uint32_t format, uint32_t size, int bpp, int linear, int dxt);
static uint8_t tex_min_alpha(const tex_t *t)
{
    const uint32_t fmt = X_FMT_FORMAT(t->format);
    SceGxmTextureFormat gf; int bpp, linear, dxt;
    if (t->cube || xbox_to_gxm(fmt, &gf, &bpp, &linear, &dxt) < 0) return 0;
    const uint32_t span = tex_span(t->format, t->size, bpp, linear, dxt);
    const uint8_t *s = span ? (const uint8_t *)guest_span(0x80000000u | t->data, span) : NULL;
    if (!s) return 0;
    g_ae_scan_bytes += span;
    /* gxm48: a LOWER BOUND of the minimum alpha (never above it, so a draw elided on it still can't fail its test), without
     * the DXT5 palette's divides, and 0 at once where a block or texel can be 0 */
    if (fmt == 0x0C) {                                     /* DXT1: a 3-colour block (c0 <= c1) with an index 3 = transparent */
        for (uint32_t i = 0; i + 8u <= span; i += 8u) {
            uint16_t c0, c1; uint32_t ix;
            memcpy(&c0, s + i, 2); memcpy(&c1, s + i + 2, 2); memcpy(&ix, s + i + 4, 4);
            if (c0 <= c1 && (ix & (ix >> 1) & 0x55555555u)) return 0;   /* some 2-bit index is 3 */
        }
        return 255;
    }
    if (fmt == 0x0E) {                                     /* DXT2/3: 16 explicit 4-bit alphas, then the colour block: exact */
        unsigned mn = 15;
        for (uint32_t i = 0; i + 16u <= span; i += 16u)
            for (unsigned k = 0; k < 8; ++k) {
                const unsigned v = s[i + k], lo = v & 15u, hi = v >> 4;
                if (lo < mn) mn = lo;
                if (hi < mn) mn = hi;
                if (!mn) return 0;
            }
        return (uint8_t)(mn * 17u);
    }
    if (fmt == 0x0F) {                                     /* DXT4/5: two alphas and their 3-bit interpolation */
        unsigned m = 255;
        for (uint32_t i = 0; i + 16u <= span; i += 16u) {
            const unsigned a0 = s[i], a1 = s[i + 1];
            unsigned b;
            if (a0 > a1) b = a1;                           /* 8 entries, all between a1 and a0 */
            else {                                         /* a0, a1, 4 between them, 6 = 0, 7 = 255: 0 only if an index is 6 */
                uint64_t bits = 0; memcpy(&bits, s + i + 2, 6);
                b = a0;
                for (unsigned k = 0; k < 16; ++k) if (((bits >> (3 * k)) & 7u) == 6u) { b = 0; break; }
            }
            if (b < m) { m = b; if (!m) return 0; }
        }
        return (uint8_t)m;
    }
    if (fmt == 0x06 || fmt == 0x12) {                      /* A8R8G8B8, swizzled / linear: the alpha byte (byte 3): exact */
        unsigned m = 255;
        for (uint32_t i = 0; i + 4u <= span; i += 4u) {
            uint32_t w; memcpy(&w, s + i, 4);
            if ((w >> 24) < m) { m = w >> 24; if (!m) return 0; }
        }
        return (uint8_t)m;
    }
    return 0;
}
static void atest_elide_(rdraw_t *d, const float *vc)
{
    const uint32_t key = d->at & 0xFFu;
    if (!d->setup_rt || (key != 5u && key != 7u)) return;   /* GREATER, GEQUAL (key 1 + NV097 func) */
    g_ae_n[AE_CHECKED]++;
    const int pk = ae_cached(d->def, 1);
    if (pk < 0) { g_ae_n[AE_PS]++; return; }
    float a = 1.0f;
    int row = -1;
    if (pk & 2) {
        row = ae_cached(d->fnv, 0);
        if (row < 0 || !d->vsc_delta) { g_ae_n[AE_VS]++; return; }
        float c = vc[row * 4];
        c = c != c ? 0.0f : c < 0.0f ? 0.0f : c > 1.0f ? 1.0f : c;
        a = c - 1.0f / 255.0f;
    }
    tex_t *t = NULL;
    if (pk & 1) {
        const rtex_t *o = &d->tex[0];
        t = (tex_t *)o->owner;
        const int am = (int)o->ua, vm = (int)o->va;
        if (o->kind != 1 || !t || t->cube || o->movie || o->palette || am > 3 || vm > 3) { g_ae_n[AE_TEX]++; return; }   /* REPEAT 0 MIRROR 1 CLAMP 2 MIRROR_CLAMP 3 */
        if (!t->amin_done) {                               /* gxm48: every scan timed (once a copy) */
            const uint64_t s0 = sceKernelGetProcessTimeWide();
            t->amin = tex_min_alpha(t); t->amin_done = 1;
            g_ae_scan_us += sceKernelGetProcessTimeWide() - s0; g_ae_scans++;
        }
        a *= (float)t->amin / 255.0f;
    }
    if (!(a >= d->atest[0] + 2.0f / 255.0f)) { g_ae_n[AE_LOW]++; return; }
    if (dpl_atest_elide == 2) { g_ae_n[AE_ELIDED]++; return; }   /* count only */
    program_t *p = program_for(d->fnv, d->def, d->bgra, d->swap_rt, d->odd, d->at & ~0xFFu);
    if (!p) { g_ae_n[AE_PENDING]++; return; }
    d->at &= ~0xFFu;
    d->prog = p->prog;
    d->u_c = p->u_c; d->u_psc = p->u_psc; d->u_fog = p->u_fog; d->u_fogp = p->u_fogp; d->u_rect = p->u_rect; d->u_atest = p->u_atest; d->u_zc = p->u_zc;
    d->pidx = (uint16_t)(p - g_progs + 1);                 /* gxm58 B2: the program's own map (R2) */
    g_ae_n[AE_ELIDED]++;
    if (g_ae_logged < 24) {
        static struct { uint32_t vs, ps, tx; } seen[24];
        const uint32_t tx = t ? t->data : 0u;
        unsigned i = 0;
        while (i < g_ae_logged && !(seen[i].vs == d->vsva && seen[i].ps == d->def && seen[i].tx == tx)) ++i;
        if (i == g_ae_logged) {
            seen[g_ae_logged].vs = d->vsva; seen[g_ae_logged].ps = d->def; seen[g_ae_logged].tx = tx; g_ae_logged++;
            RLOG("ALPHA TEST ELISION: vs %08X ps %08X%s: test %s %.3f elided (t0 %08X fmt %02X min alpha %u; c[%d].x %.3f)\n",
                 d->vsva, d->def, pk == 1 ? " (t0.a)" : pk == 2 ? " (v0.a)" : pk == 3 ? " (t0.a * v0.a)" : " (1)", key == 5u ? ">" : ">=",
                 (double)d->atest[0], tx, t ? (unsigned)X_FMT_FORMAT(t->format) : 0u, t ? (unsigned)t->amin : 0u, row,
                 row >= 0 ? (double)vc[row * 4] : 0.0);
        }
    }
}
/* gxm48: the check, 1 in 32 of the draws it looks at timed (two clock reads, ~1 us each on the Vita) */
static void atest_elide(rdraw_t *d, const float *vc)
{
    const uint32_t key = d->at & 0xFFu;
    if (!d->setup_rt || (key != 5u && key != 7u)) return;   /* atest_elide_'s own first test: nothing to time */
    if (++g_ae_tick & 31u) { atest_elide_(d, vc); return; }
    const uint64_t c0 = sceKernelGetProcessTimeWide();
    atest_elide_(d, vc);
    g_ae_chk_us += sceKernelGetProcessTimeWide() - c0; g_ae_chk_t++;
}

/* gxm58 B2: the draw's program (pidx: 1 + its g_progs index, taken with prog / u_c), NULL when none or out of the table */
static inline const program_t *draw_prog(const rdraw_t *d) { return d->pidx && d->pidx <= g_nprogs ? &g_progs[d->pidx - 1u] : NULL; }
/* gxm58 B2: the rows a draw uploads, from the full slot array vc (after the lamp-light copy and N14's tokens). Not packed:
 * the window vc[0 .. c_n), as before. Packed: the PROGRAM's map (R2: the draw's own program, never the live switch) gathered
 * into tmp (the caller's stack). Slots the draw doesn't have (setup_rt's truncated record, c_n < the window) are not
 * gathered - the window upload leaves them too. Returns the rows; *out what to upload. */
static unsigned g_vr_draws, g_vr_up_rows;
static int vc_upload(const rdraw_t *d, const float *vc, float *tmp, const float **out)
{
    *out = vc;
    const program_t *pp = draw_prog(d);
    const vu_map_t *v = pp && g_vu ? &g_vu[pp - g_progs] : NULL;   /* REV 3: the map block (none: nothing is packed) */
    if (!v || !v->m) return d->c_n;
    int m = 0;
    while (m < v->m && (int)v->map[m] < d->c_n) { memcpy(tmp + 4 * m, vc + 4u * v->map[m], 16); ++m; }
    g_vr_draws++; g_vr_up_rows += (unsigned)m;
    *out = tmp;
    return m;
}
#include "dpl_gxd.inc"                     /* the direct GXM draw path (menu DRAW PATH, rtrig gxd=) */

/* gxm47 (GPU_HALF_SPEC section 6, N14's D3 check): VERTEX CONSTANT DIGEST - every drawn record's uploaded vertex constant
 * window (c_n, then its rows' bits) folded with FNV-1a 64 on words, in windows of 150 guest presents. The windows are cut on
 * the present record's stamp (xd3d_r_present's frame, the guest's Present number, written on the recording side), so they
 * do not depend on how far the render thread lags. Menu row only (DEBUG, DRAW RECORDS, the Port's): no rtrig key. Latched
 * at each present (a frame is folded whole or not at all); a window is logged only when it was open from its first present.
 * Off: one load and a branch a draw (g_vcd_on, the render thread's), a few stores and a relaxed load a present. */
int dpl_vc_digest = 0;                                 /* the menu row's default */
#define VCD_BASIS 0xCBF29CE484222325ull
#define VCD_PRIME 0x00000100000001B3ull
static int g_vcd_on;                                   /* the switch, latched at each present: frames folded whole */
static uint64_t g_vcd_fh; static uint32_t g_vcd_fn;    /* this frame: the drawn records since the last present */
static uint64_t g_vcd_wh; static uint32_t g_vcd_wn, g_vcd_wp, g_vcd_w; static int g_vcd_open;   /* the window */
static inline uint64_t vcd_word(uint64_t h, uint32_t w) { return (h ^ w) * VCD_PRIME; }
static inline __attribute__((always_inline)) void vcd_fold(const float *vc, int c_n)
{
    uint64_t h = vcd_word(g_vcd_fh, (uint32_t)c_n);
    const uint8_t *b = (const uint8_t *)vc;
    for (unsigned i = 0, nw = (unsigned)c_n * 4u; i < nw; ++i) { uint32_t w; memcpy(&w, b + i * 4u, 4); h = vcd_word(h, w); }
    g_vcd_fh = h; g_vcd_fn++;
}
static void vcd_present(uint32_t s)                    /* exec_present, first thing: s = the present's stamp */
{
    if (g_vcd_on) {                                    /* the frame ending here was folded whole */
        const uint32_t w = s / 150u;
        if (g_vcd_open && w != g_vcd_w) {              /* the window's last present never came */
            RLOG("[vcdig] [fail] presents %u..%u: present %u after %u of its 150: window dropped\n",
                 g_vcd_w * 150u, g_vcd_w * 150u + 149u, s, g_vcd_wp);
            g_vcd_open = 0;
        }
        if (!g_vcd_open && s % 150u == 0u) {           /* a window opens only at its first present */
            g_vcd_open = 1; g_vcd_w = w; g_vcd_wh = VCD_BASIS; g_vcd_wn = g_vcd_wp = 0;
        }
        if (g_vcd_open) {
            uint64_t h = vcd_word(g_vcd_wh, (uint32_t)g_vcd_fh);
            h = vcd_word(h, (uint32_t)(g_vcd_fh >> 32));
            g_vcd_wh = vcd_word(h, g_vcd_fn);
            g_vcd_wn += g_vcd_fn; g_vcd_wp++;
            if (s % 150u == 149u) {
                if (g_vcd_wp == 150u) RLOG("[vcdig] presents %u..%u: %u draws, digest %016llX\n",
                                           w * 150u, w * 150u + 149u, g_vcd_wn, (unsigned long long)g_vcd_wh);
                else RLOG("[vcdig] [fail] presents %u..%u: %u presents of 150 (a stamp repeated or skipped): not logged\n",
                          w * 150u, w * 150u + 149u, g_vcd_wp);
                g_vcd_open = 0;
            }
        }
    } else g_vcd_open = 0;
    g_vcd_fh = VCD_BASIS; g_vcd_fn = 0;
    const int on = __atomic_load_n(&dpl_vc_digest, __ATOMIC_RELAXED) != 0;   /* for the next frame */
    if (on != g_vcd_on)
        RLOG("[vcdig] VERTEX CONSTANT DIGEST %s after present %u%s\n", on ? "on" : "off", s,
             on ? " (the first window logged starts at the next multiple of 150)" : "");
    g_vcd_on = on;
}

/* A recorded draw onto vitaGL (vitaGL's thread), in the order the draw used to make its calls in. */
/* gxm85 WOULD-DROP TIME (GPU backend, 12-16; ADD96 BA121; research/gpu_wdtime_1216): what one BOUNDS DROP drop saves on the render
 * thread (core 1), measured inside one run instead of by an A/B (block noise there is ~40 us a drop). With BOUNDS DROP 2 (COUNT) and
 * int dpl_bd_wdtime = 1 (the row WOULD-DROP TIME; initializer 0 = the row's default, OFF), 1 in 8 of the draws bd_test finds empty
 * are timed from right after the test to the draw's end: texture make, bind, state, uniforms, submit = the steps a drop skips.
 * [0] exec_draw (the whole way: xgl_exec_draw via gxd_draw, or vitaGL), [1] series.inc's se_short (a DRAW SERIES member the short way).
 * A short-way member that se_short gives back (it is drawn the whole way next) is not counted (g_wd_lost). 1 in 64 adds an empty
 * clock pair (the timer's own cost). Render thread only; the 5 s report reads and zeroes the counts at any moment (as gxm51's).
 * Off: bd_test's caller tests the switch only for a draw it found empty in COUNT; nothing else runs. */
int dpl_bd_wdtime = 0;
static uint64_t g_wd_t0, g_wd_us[2], g_wd_e_us;
static unsigned g_wd_k, g_wd_seq, g_wd_all[2], g_wd_n[2], g_wd_e_n, g_wd_lost, g_wd_leak, g_wd_heads, g_wd_hmem;
static uint8_t g_wd_last;                   /* exec_draw's draw was found empty in COUNT (exec_series reads it for a series head) */
static void wd_start(unsigned k)
{
    g_wd_all[k]++;
    const unsigned q = g_wd_seq++;
    if (q & 7u) return;
    if (g_wd_t0) g_wd_leak++;               /* a timed draw that never reached its end: a [fail] in the 5 s line */
    if (!(q & 63u)) { const uint64_t e0 = sceKernelGetProcessTimeWide(); g_wd_e_us += sceKernelGetProcessTimeWide() - e0; g_wd_e_n++; }
    g_wd_k = k; g_wd_t0 = sceKernelGetProcessTimeWide();
}
static inline void wd_end(void)
{
    if (!g_wd_t0) return;
    g_wd_us[g_wd_k] += sceKernelGetProcessTimeWide() - g_wd_t0; g_wd_n[g_wd_k]++; g_wd_t0 = 0;
}
/* gxm85 end */
#define RAIN_PART 3
#include "gxm/rain.inc"                    /* gxm97: the camera, the cloud picture, the streaks */
#define WHEEL_PART 2
#include "gxm/wheel.inc"                   /* gxm100: the marks and the spray */
#define HD_PART 2
#include "gxm/hdswap.inc"                  /* port (12-26) HD MODELS: our vertices and pictures in the game's draw */
static void exec_draw(uint8_t *pl)
{
    GP_DRAW_BEGIN();                                       /* gxm_prof.inc: this draw's stages */
    SP_DRAW_BEGIN(gp_t);                                   /* gxm62: 1 draw in 16 split further */
    rdraw_t *d = (rdraw_t *)pl;
    bd_draw_begin();                                       /* gxm51 rev 2: BOUNDS DROP's latch + flag, before any return */
    /* gxm/recside.inc: the combiner block - kept when the record brings one, put back when it says "the same", before
     * anything below can return (the next record's "the same" means this one's block) */
    if (d->psc_mode == 1) memcpy(g_psc_rt, pl + d->psc_off, sizeof g_psc_rt);
    else if (d->psc_mode == 2) memcpy(pl + d->psc_off, g_psc_rt, sizeof g_psc_rt);
#if DPL_N14
    if (d->vsc_tok_n)   /* gxm47 N14: the record's tokens evaluated into its own rows: every reader below sees values */
        xd3d_n14_apply((float *)(pl + d->vsc_off), d->vsc_delta ? d->vsc_lo : 0u,
                       d->vsc_delta ? d->vsc_n : (unsigned)d->c_rec, (const xd3d_vtok_t *)(pl + d->vsc_tok_off), d->vsc_tok_n);
#endif
    const float *vc = (const float *)(pl + d->vsc_off);   /* the vertex constants uploaded: the record's, or (vscdelta) */
    if (d->vsc_delta) {                                    /* the render thread's copy - updated by every record, drawn or not */
        if (d->vsc_n) memcpy(&g_vsc_rt[d->vsc_lo][0], pl + d->vsc_off, (size_t)d->vsc_n * 16u);
        vc = &g_vsc_rt[0][0];
        g_vsc_rows += d->vsc_n; g_vsc_recs++;
        if (dpl_gxm_prof) vu_span(d->vsc_lo, d->vsc_n);     /* gxm50 (RENDER THREAD PROFILER on) */
    }
    SP(SP_CONST);                                          /* gxm62: psc / N14 / vsc copies */
    if (d->late == 1 && !late_attributes(d)) return;   /* gxm/recside.inc (dpl_rec_late): the inputs made here */
    if (d->late == 2) late_verify(d);                 /* dpl_rec_late = 2: the late ones checked against the record's */
    SP(SP_LATE);                                           /* gxm62 */
    if (__builtin_expect(d->hd, 0)) hd_texs(d, &g_hd.mesh[g_hd.map[d->hd - 1u].first]);   /* port (12-26): before the program is chosen (by the pictures' formats) */
    if (d->setup_rt && !setup_on_rt(d)) return;
    if (__builtin_expect(d->u_c >= 0 && !draw_prog(d), 0)) {   /* gxm58 B2 (R2): a draw with uniforms always has its program */
        if (!g_fs[3]++) RLOG("[fail] VERTEX CONSTANTS PACKED (gxm58): a draw's program index %u is not in the table (%u programs; vs %08X): skipped\n",
                             (unsigned)d->pidx, g_nprogs, d->vsva);
        return;
    }
    if (d->vchk_off) {                                     /* vsccheck=1: the copy against the whole window */
        int n = d->c_n < d->c_rec ? d->c_n : d->c_rec;
        if (n > 0 && memcmp(vc, pl + d->vchk_off, (size_t)n * 16u) && g_vsc_bad++ < 8)
            RLOG("vsccheck: vs %08X: the render thread's constants differ from the draw's (%d rows, frame %u)\n", d->vsva, n, g_frame);
    }
    GP_T(GP_SETUP);
    SP_SETUP_END(gp_t);                                    /* gxm62: setup's parts committed (they sum to GP_SETUP's time) */
    if (!resolve_inputs(d)) { g_fs[1]++; return; }        /* gxm51: vc2_resolve sets g_bd_ok for this draw's entries */
    GP_T(GP_INPUTS);
    SP_INPUTS_END(gp_t);                                   /* gxm62: the inputs' parts (and g_sp_on off) */
    if (g_bd_on) {                                       /* gxm51 BOUNDS DROP: after the inputs, before textures / state / submit */
        uint64_t bt0 = 0;                                  /* gxm59: a timed sample's kind rotates (g_bd_tk), one clock pair each */
        if (dpl_gxm_prof && !(g_bd_seq++ & 63u)) {
            static unsigned kr;
            g_bd_tk = kr++ & 3u;
            if (g_bd_tk == 3u) { const uint64_t e0 = sceKernelGetProcessTimeWide(); g_bd_k_us[3] += sceKernelGetProcessTimeWide() - e0; g_bd_k_n[3]++; }
            else if (g_bd_tk == 0u) bt0 = sceKernelGetProcessTimeWide();
        }
        const int empty = bd_test(d, vc);
        g_bd_tk = 4u;
        if (bt0) { const uint64_t dt = sceKernelGetProcessTimeWide() - bt0; g_bd_t_us += dt; g_bd_t_n++; g_bd_k_us[0] += dt; g_bd_k_n[0]++; }
        if (empty && g_bd_on == 1) { g_fs[2]++; return; }
        if (empty && g_bd_on == 2) { g_wd_last = 1; if (dpl_bd_wdtime) wd_start(0); }   /* gxm85 WOULD-DROP TIME */
    }
    if (g_garbcheck) garb_check(d, vc);
    /* LAMP LIGHT ON WALLS off (dpl_wall_lights): the world programs 0x316B88 (detailed buildings, streets) and 0x31A4E0
     * add a baked lamp light - the second vertex colour's upper half, max(v12 - 0.5, 0) * 2 - scaled by hardware
     * constant c[110].x (0x316B88 slot 46: r10 = r9 * c[110].x + sun / ambient) to their light; the street lamps' and
     * lit signs' pools on walls and pavements at night. This draw's upload gets a copy with c[110].x = 0; the sun, the
     * ambient and every other program keep the game's constants (other programs use c[110] for other things). */
    /* LAMP LIGHT ON FLOORS off (dpl_floor_lights, r216, an experiment): the ground's draws of the same programs have
     * c[110] = 0 and c[111].x > 0 (census floor2_vs282 / vs283, 2026-10-20) - their light is the prelit blend
     * oD0 = (sun + ambient) * c[111].x * v12 + (sun + ambient) * (1 - c[111].x): the lamps' pools on the pavement are
     * baked into v12 there. c[111].x = 0 leaves the sun and the ambient alone (the ground's other baked shading goes
     * too). */
    if ((!dpl_wall_lights || !dpl_floor_lights) && (d->vsva == 0x00316B88u || d->vsva == 0x0031A4E0u) && d->c_n > 111) {
        const int wall = !dpl_wall_lights && vc[110 * 4] != 0.0f;
        const int flr = !dpl_floor_lights && vc[110 * 4] == 0.0f && vc[111 * 4] != 0.0f;
        if (wall || flr) {
            static float wl[192 * 4];
            memcpy(wl, vc, (size_t)d->c_n * 16u);
            if (wall) wl[110 * 4] = 0.0f;
            if (flr) wl[111 * 4] = 0.0f;
            vc = wl;
        }
    }
    {   const uint64_t t0 = dpl_gxm_prof ? sceKernelGetProcessTimeWide() : 0u;   /* the textures tex_request captured (g_defer_tex); gxm63 (A): timed only with the profiler on */
        for (unsigned t = 0; t < 4; ++t) if (d->tex[t].rq) bind_texture(t, &d->tex[t]);
        if (t0) g_resolve_tex_us += sceKernelGetProcessTimeWide() - t0; }
    if (dpl_atest_elide && !d->hd) atest_elide(d, vc);              /* gxm46: the test dropped where it can't fail */
    if (g_vcd_on && d->u_c >= 0 && d->c_n > 0) vcd_fold(vc, d->c_n);   /* gxm47: VERTEX CONSTANT DIGEST (the window uploaded) */
    if (dpl_gxm_prof && d->u_c >= 0 && d->c_n > 0) { const program_t *pp_ = draw_prog(d); vu_draw(d->prog, pp_ && prog_um(pp_) ? prog_um(pp_) : d->c_n); }   /* gxm50 (profiler on); gxm58: what is uploaded */
    GP_T(GP_TEXMAKE);
    g_exec_ps = d->def;                                    /* (texpeek=) */
    g_wet_now = !(d->at & WET_BIT) ? 0 : d->vsva == WET_SKY_VA || (d->at & WET_SNOW) ? 2 : 1;   /* gxm93: a run's members share the key, so series.inc's own binds see it too */
    if (__builtin_expect((d->at & CAR_BIT) != 0u, 0)) { env_make(); g_env_drawn++; g_wet_now = d->prog < sizeof g_prog_wet && g_prog_wet[d->prog] ? 3 : 0; }   /* port (12-26): 0 = the game's program stands in */
    else if (__builtin_expect(g_wet_now, 0)) { g_wet_drawn += g_wet_now == 1; g_wet_olds += (d->at & WET_OLD) != 0u; if (!g_view.ok) view_take(d, vc);   /* gxm97 */
        if (d->prog < sizeof g_prog_wet && !g_prog_wet[d->prog]) g_wet_now = 0; }   /* gxm99: a dry program stands in: its own texture 1 (the day road's is a cube) */
    if (__builtin_expect(d->hd, 0)) { hd_draw(d, vc, pl); wd_end(); return; }   /* port (12-26) HD MODELS */
    if (g_gxd) {                                           /* GXM direct (dpl_gxd.inc): the textures and the state as below */
        for (unsigned t = 0; t < 4; ++t) exec_tex(t, &d->tex[t]);
        glActiveTexture(GL_TEXTURE0);
        GP_T(GP_TEXBIND);
        state_apply(&d->st);
        GP_T(GP_STATE);
        if (gxd_draw(d, vc, pl)) { GP_T(GP_SUBMIT); GP_DRAWN(1); wd_end(); return; }   /* (gxm85) */
        GP_T(GP_SUBMIT);
    }                                                      /* else vitaGL's draw, as before */
    glUseProgram(d->prog);
    for (unsigned i = 0; i < d->nattr; ++i) {
        const rattr_t *a = &d->attr[i];
        if (a->kind == 1) {
            glDisableVertexAttribArray(a->r);
            glVertexAttrib4fv(a->r, a->v);
        } else {
            glBindBuffer(GL_ARRAY_BUFFER, a->vbo);
            vglBufferData(GL_ARRAY_BUFFER, a->ptr);
            glEnableVertexAttribArray(a->r);
            if (a->kind == 2) glVertexAttribPointer(a->r, 4, GL_FLOAT, GL_FALSE, 16, (const void *)0);
            else glVertexAttribPointer(a->r, a->size, a->type, a->norm, a->stride, (const void *)(uintptr_t)a->offset);
        }
    }
    GP_T(GP_SUBMIT);                                       /* vitaGL's inputs count as its submit */
    for (unsigned t = 0; t < 4; ++t) exec_tex(t, &d->tex[t]);
    glActiveTexture(GL_TEXTURE0);
    GP_T(GP_TEXBIND);
    state_apply(&d->st);
    GP_T(GP_STATE);
    if (d->u_c >= 0) {                                     /* gxm58 B2: the packed rows, or the window (vc_upload) */
        float vr_tmp[192 * 4]; const float *up_;            /* (on the stack: no thread shares it) */
        const int rows_ = vc_upload(d, vc, vr_tmp, &up_);
        if (rows_ > 0) glUniform4fv(d->u_c, rows_, up_);
    }
    if (d->u_psc >= 0) glUniform4fv(d->u_psc, 18, (const float *)(pl + d->psc_off));
    if (d->u_fog >= 0) glUniform4fv(d->u_fog, 1, d->fog);
    if (d->u_fogp >= 0) glUniform4fv(d->u_fogp, 1, d->fogp);
    if (d->u_rect >= 0) glUniform4fv(d->u_rect, 4, d->rect);
    if (d->u_atest >= 0) glUniform4fv(d->u_atest, 1, d->atest);
    if (d->u_zc >= 0) { const float zc[4] = { d->st.zc[0], d->st.zc[1], 0.0f, 0.0f }; glUniform4fv(d->u_zc, 1, zc); }
    if (d->dkind == 2) {                                   /* indices in the record: quad lists (as triangles) and copied ones */
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        glDrawElements(d->mode, d->n, GL_UNSIGNED_SHORT, d->lidx == 1 ? (const void *)d->idx : (const void *)(pl + d->qidx_off));   /* gxm45 */
    } else if (d->dkind == 1) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_ibo);
        vglBufferData(GL_ELEMENT_ARRAY_BUFFER, (void *)d->idx);
        glDrawElements(d->mode, d->n, GL_UNSIGNED_SHORT, NULL);
    } else {
        glDrawArrays(d->mode, 0, d->n);
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    GP_T(GP_SUBMIT);
    GP_DRAWN(0);
    wd_end();                                              /* gxm85 */
}
#define SERIES_RT
#include "gxm/series.inc"                  /* gxm69: exec_series, a held record with its members */

/* DPL_SHOT=<seconds>: every so many seconds the frame about to be shown goes to ux0:data/DPLVita/shot.bmp,
 * halved to 480x272 (fetch it over FTP; nothing else on this setup sees the screen). */
static void screenshot(void)
{
    static int every = -1;
    static uint64_t last;
    if (every < 0) { const char *e = getenv("DPL_SHOT"); every = e ? atoi(e) : 0; }
    if (!every) return;
    uint64_t now = sceKernelGetProcessTimeWide();
    if (now - last < (uint64_t)every * 1000000u) return;
    last = now;
    static uint8_t *px, *bmp;
    const int W = 480, H = 272, row = W * 3;
    if (!px) { px = (uint8_t *)malloc(DISP_W * DISP_H * 4); bmp = (uint8_t *)malloc(54 + row * H); }
    if (!px || !bmp) return;
    glReadPixels(0, 0, DISP_W, DISP_H, GL_RGBA, GL_UNSIGNED_BYTE, px);
    uint8_t *h = bmp;
    memset(h, 0, 54);
    uint32_t size = 54 + row * H;
    h[0] = 'B'; h[1] = 'M'; memcpy(h + 2, &size, 4); h[10] = 54; h[14] = 40;
    int32_t w32 = W, h32 = H; memcpy(h + 18, &w32, 4); memcpy(h + 22, &h32, 4);
    h[26] = 1; h[28] = 24;
    for (int y = 0; y < H; ++y)               /* glReadPixels rows run bottom-up, as a BMP's do */
        for (int x = 0; x < W; ++x) {
            const uint8_t *s0 = px + ((size_t)(2 * y) * DISP_W + 2 * x) * 4;
            uint8_t *d = bmp + 54 + (size_t)y * row + x * 3;
            d[0] = s0[2]; d[1] = s0[1]; d[2] = s0[0];
        }
    SceUID fd = sceIoOpen("ux0:data/DPLVita/shot.bmp", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) { sceIoWrite(fd, bmp, size); sceIoClose(fd); }
}

/* The bound target at full size as a 24-bit BMP (render thread): the file's bytes and *size, or NULL (no memory).
 * gxm37: shared by the census shot and DPL_SHOT_AT. */
static uint8_t *shot_bmp(uint32_t *size_out)
{
    static uint8_t *px;
    const int W = DISP_W, H = DISP_H, row = W * 3;
    uint32_t size = 54 + (uint32_t)row * H;
    if (!px) px = (uint8_t *)malloc((size_t)W * H * 4 + size);
    if (!px) return NULL;
    uint8_t *bmp = px + (size_t)W * H * 4;
    glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
    memset(bmp, 0, 54);
    bmp[0] = 'B'; bmp[1] = 'M'; memcpy(bmp + 2, &size, 4); bmp[10] = 54; bmp[14] = 40;
    int32_t w32 = W, h32 = H; memcpy(bmp + 18, &w32, 4); memcpy(bmp + 22, &h32, 4);
    bmp[26] = 1; bmp[28] = 24;
    for (int y = 0; y < H; ++y)               /* both bottom-up */
        for (int x = 0; x < W; ++x) {
            const uint8_t *s0 = px + ((size_t)y * W + x) * 4;
            uint8_t *d = bmp + 54 + (size_t)y * row + x * 3;
            d[0] = s0[2]; d[1] = s0[1]; d[2] = s0[0];
        }
    *size_out = size;
    return bmp;
}
/* gxm41: a requested census (SELECT + TRIANGLE) with SPEED BLUR + GLOW on: each of our targets as this frame's chain
 * left it, ux0:data/DPLVita/census_<k>_t<e>.bmp (32-bit BMP, alpha kept; e = the log's target number), and the game
 * frame texture's real size. Render thread, at the census frame's present (the display bound); diagnosis only. */
static int ux0_room(uint64_t need, const char *what, const char *files);   /* gxm36 (below) */
static void census_glr_dump(void)
{
    static uint8_t *px;                       /* the largest target (512x512) + its BMP */
    const uint32_t cap = 512u * 512u * 4u;
    if (!px) px = (uint8_t *)malloc(2u * cap + 54u);
    if (!px) { RLOG("[fail] census glow: no memory for the target dump\n"); return; }
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_fbo_tex);
    {   const SceGxmTexture *gx = vglGetGxmTexture(GL_TEXTURE_2D);
        RLOG("census glow: game frame texture %u = %ux%u in GXM (the records' target %dx%d); %s\n", g_fbo_tex,
             gx ? sceGxmTextureGetWidth(gx) : 0u, gx ? sceGxmTextureGetHeight(gx) : 0u, g_tw, g_th, g_census_name); }
    unsigned n = 0;
    for (unsigned e = 1; e <= GLR_MAX; ++e) {
        if (!g_glr_rt[e - 1].fbo) continue;
        glBindTexture(GL_TEXTURE_2D, g_glr_rt[e - 1].tex);
        const SceGxmTexture *gx = vglGetGxmTexture(GL_TEXTURE_2D);
        const uint32_t w = gx ? sceGxmTextureGetWidth(gx) : 0u, h = gx ? sceGxmTextureGetHeight(gx) : 0u;
        if (!w || !h || w * h * 4u > cap) { RLOG("[fail] census glow: target %u is %ux%u - not dumped\n", e, w, h); continue; }
        const uint32_t size = 54u + w * h * 4u;
        if (!ux0_room(size, "census target", "census_*_t*.bmp")) break;
        char path[64];
        SceIoStat st;
        snprintf(path, sizeof path, "ux0:data/DPLVita/%s_t%u.bmp", g_census_name, e);
        if (sceIoGetstat(path, &st) >= 0) { RLOG("[fail] census glow: %s is there already - not overwritten\n", path); continue; }
        glBindFramebuffer(GL_FRAMEBUFFER, g_glr_rt[e - 1].fbo);
        glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, px);   /* bottom-up rows, as a BMP's */
        uint8_t *bmp = px + cap;
        memset(bmp, 0, 54);
        bmp[0] = 'B'; bmp[1] = 'M'; memcpy(bmp + 2, &size, 4); bmp[10] = 54; bmp[14] = 40;
        const int32_t w32 = (int32_t)w, h32 = (int32_t)h; memcpy(bmp + 18, &w32, 4); memcpy(bmp + 22, &h32, 4);
        bmp[26] = 1; bmp[28] = 32;
        for (uint32_t i = 0; i < w * h; ++i) {   /* RGBA -> BGRA */
            const uint8_t *s = px + i * 4u; uint8_t *d = bmp + 54 + i * 4u;
            d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3];
        }
        const SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        if (fd < 0) { RLOG("[fail] census glow: can't create %s (0x%08X)\n", path, (unsigned)fd); continue; }
        const int wr = sceIoWrite(fd, bmp, size);
        sceIoClose(fd);
        if (wr != (int)size) { RLOG("[fail] census glow: short write to %s\n", path); continue; }
        RLOG("census glow: target %u (%ux%u) -> %s_t%u.bmp\n", e, w, h, g_census_name, e);
        n++;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);     /* the display again (exec_present had it bound) */
    gs_invalidate();
    RLOG("census glow: %u target%s dumped\n", n, n == 1 ? "" : "s");
}
/* census=1 shot=1: the census frame at full size, ux0:data/DPLVita/census.bmp (render thread, before the swap);
 * gxm38: census_<k>.bmp for a requested census (g_census_name) */
static void shot_full(void)
{
    uint32_t size;
    uint8_t *bmp = shot_bmp(&size);
    if (!bmp) { RLOG("census shot: no memory\n"); return; }
    char path[64];
    snprintf(path, sizeof path, "ux0:data/DPLVita/%s.bmp", g_census_name);
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) { RLOG("census shot: can't write %s.bmp (0x%08X)\n", g_census_name, (unsigned)fd); return; }
    sceIoWrite(fd, bmp, size);
    sceIoClose(fd);
    RLOG("census shot: %s.bmp written\n", g_census_name);
    if (dpl_glow_real && strcmp(g_census_name, "census")) census_glr_dump();   /* gxm41: a requested census */
}

/* gxm37 DPL_SHOT_AT=<present>[,<present>...] (env.txt; at most SHOT_AT_MAX): the frame of those guest Present numbers
 * (xd3d_r_present's frame, the guest's own count: the same frame in two runs of one replay, also when the draw passes run
 * on the render thread, where dpl_pad_frame has already moved on) to ux0:data/DPLVita/shot_p<present>_<k>.bmp, full size
 * (960x544, ~1.5 MB), never over an older file (k = 1, 2, ...: one per run). It is the frame as the game made it, before
 * the frame-rate line, which differs between runs. A Present number passed without a present (a menu hold) is taken at
 * the next present, with a [fail] line naming both. For a pixel diff of two replay legs: keep the render scale fixed
 * (DYNAMIC moves the drawn size with the wall clock) and pick presents after the shader cache is warm. */
#define SHOT_AT_MAX 4
static uint32_t g_shot_at[SHOT_AT_MAX];
static unsigned g_shot_at_n, g_shot_at_next;
static uint32_t shot_at_due(unsigned frame)   /* the present's thread (xd3d_r_present): frame + 1 when a shot is due, else 0 */
{
    static int init;
    if (!init) {
        init = 1;
        const char *e = getenv("DPL_SHOT_AT");
        for (const char *q = e; q && *q && g_shot_at_n < SHOT_AT_MAX;) {
            char *end;
            const unsigned long v = strtoul(q, &end, 10);
            if (end == q) { RLOG("[fail] DPL_SHOT_AT: \"%s\" is not a list of Present numbers (stopped at \"%s\")\n", e, q); break; }
            g_shot_at[g_shot_at_n++] = (uint32_t)v;
            q = *end == ',' ? end + 1 : end;
            if (*end && *end != ',') { RLOG("[fail] DPL_SHOT_AT: \"%s\": stopped at \"%s\"\n", e, end); break; }
            if (*q && g_shot_at_n == SHOT_AT_MAX) RLOG("[fail] DPL_SHOT_AT: \"%s\": only the first %u are taken\n", e, SHOT_AT_MAX);
        }
        for (unsigned i = 1; i < g_shot_at_n; ++i)   /* ascending */
            for (unsigned j = i; j > 0 && g_shot_at[j - 1] > g_shot_at[j]; --j) { uint32_t t = g_shot_at[j]; g_shot_at[j] = g_shot_at[j - 1]; g_shot_at[j - 1] = t; }
        if (g_shot_at_n) {
            char l[96]; unsigned n = 0;
            for (unsigned i = 0; i < g_shot_at_n; ++i) n += (unsigned)snprintf(l + n, sizeof l - n, "%s%u", i ? ", " : "", g_shot_at[i]);
            RLOG("DPL_SHOT_AT: %u screenshot%s, at Present %s (shot_p<present>_<k>.bmp)\n", g_shot_at_n, g_shot_at_n > 1 ? "s" : "", l);
        }
    }
    if (g_shot_at_next >= g_shot_at_n || frame < g_shot_at[g_shot_at_next]) return 0;
    const uint32_t asked = g_shot_at[g_shot_at_next];
    while (g_shot_at_next < g_shot_at_n && g_shot_at[g_shot_at_next] <= frame) g_shot_at_next++;   /* passed ones: this shot */
    if (asked != frame) RLOG("[fail] DPL_SHOT_AT: Present %u had no present of its own; taken at Present %u\n", asked, frame);
    return frame + 1u;
}

/* The census frame done (game thread, at its present): the lines to ux0:data/DPLVita/census.txt */
/* rtrig.txt dump=A:L[,A:L...] (hex) - or dump=spool, the streamer's manager [0x339A38] (0x18000 bytes) and planner
 * [manager + 0x12ECC] (0x6000): guest memory as it is, into ux0:data/DPLVita/dump<n>_<address>.bin behind a
 * header of eight words (address, length, game frame, LOD camera x y z as floats, 0, 0), n counting the
 * requests - two dumps (ground there / gone) are diffed on the PC. Each new rtrig.txt with dump= takes another. */
static void mem_dump_one(unsigned n, uint32_t a, uint32_t len)
{
    if (a < 0x10000u || len == 0 || len > 0x100000u) { RLOG("dump: %08X+%X refused\n", a, len); return; }
    const void *src = guest_span(a, len);
    if (!src) { RLOG("dump: %08X+%X not contiguous\n", a, len); return; }
    char path[64];
    snprintf(path, sizeof path, "ux0:data/DPLVita/dump%u_%08X.bin", n, a);
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) { RLOG("dump: can't write %s (0x%08X)\n", path, (unsigned)fd); return; }
    uint32_t hd[8] = { a, len, g_frame, X_M32(0x39BEC0u), X_M32(0x39BEC4u), X_M32(0x39BEC8u), 0, 0 };
    sceIoWrite(fd, hd, sizeof hd);
    sceIoWrite(fd, src, len);
    sceIoClose(fd);
    RLOG("dump: %s (%08X, %u bytes, frame %u)\n", path, a, len, g_frame);
}
/* rtrig.txt snapshot=1 (once per rtrig write): the whole guest memory for the decomp harness to replay (its P2
 * agent-independence check and real-state fixtures) - ux0:data/DPLVita/snap<N>.bin:
 *   header 64 bytes: "DPLSNAP1", u32 version 1, frame, arena bytes, image lo, image hi, image arena offset,
 *                    page-table entries (1M), then reserved zeros;
 *   the page table g_xpt (1M u32: virtual page -> arena byte offset, unmapped pages -> the trash page's offset);
 *   the arena g_xram (physical RAM [0, 64 MB), the XBE image copy, the trash page).
 * Taken at the present on the game thread, so it is a frame boundary; the game stalls while ~70 MB are written. */
/* r418 (port, 11-10; the coordinator's format): host state behind the arena, for the decomp harness's frame-0 offload
 * prepare (dpl_offload_publish / _prepare read it and it is not in guest memory; the snapshot is taken in
 * present_game_head, just before the hand-off's publish + prepare, dpl_offload.c). Tagged chunks to the end of the file:
 * char tag[4], u32 len, payload[len] (a multiple of 4); a loader skips a tag it does not know by len, and a known tag
 * with an unknown format with a [fail] line. Both payloads: u32 format (1), u32 count, then count entries of
 * char name[32] (the C symbol, NUL-padded; looked up by exact match), u32 bytes, data[bytes] padded to 4.
 *   "HOST" here, with the snapshot: dpl_arena_span (12); dpl_offload_shadow (u32 n, then n x {u32 material, u32 value},
 *          insertion order: region N-1's +0x18 words, which publish writes after the snapshot; seed with
 *          dpl_offload_w18_put in that order); dpl_up_dirty (8192); dpl_up_rng (nrng x 8); dpl_up_nrng,
 *          dpl_up_rng_over, dpl_up_row_seen (4 each); R467: dpl_lcpriv_guest (4; the light cache private block's guest
 *          address, dpl_par.c tp_init; 0 = none).
 *   "HPRE" the state as this frame's prepare sees it (after the menu): appended by dpl_offload.c at the hand-off's
 *          decision, held and menu frames too: the nine offload switches by name (4 each) and dpl_offload_path =
 *          { mode, slot, path, sort_region }: path 0 overlapped (publish + prepare into slot), 1 held (a level change),
 *          2 a menu frame, 3 no prepare (mode 0 / 1, or switched off), 255 no decision came (a [fail]). With no hand-off
 *          (mode 0: DplFrameDraw runs the lift and this runs from the present) mem_snapshot writes it at once, path 3.
 * An entry whose symbol a build lacks (weak, no decomp side) is left out. The array sizes are the decomp's
 * (dpl_lod_upw_hle.c: dpl_up_dirty[0x10000 / 8], dpl_up_rng[DPL_UP_RNG = 1024][2]; dpl_offload_hle.c SH_CAP 4096). */
extern uint32_t dpl_arena_span[3] __attribute__((weak));
/* P2 (11-10, phase 2): dpl_lod_offload_hle.c's own host state - the block pairs, the arena copy's bookkeeping, the gallocs,
 * the UP staging's last slots - in its layout (u32 words, format 1, 864 bytes; the decomp's comment above the function) */
uint32_t dpl_offload_lod_state(void *out, uint32_t cap) __attribute__((weak));
uint32_t dpl_offload_w18_count(void) __attribute__((weak));
uint32_t dpl_offload_w18_mat(uint32_t i) __attribute__((weak));
int dpl_offload_w18_get(uint32_t mat, uint16_t *v) __attribute__((weak));
extern uint8_t dpl_up_dirty[8192] __attribute__((weak));
extern uint32_t dpl_up_rng[1024][2] __attribute__((weak));
extern uint32_t dpl_up_nrng __attribute__((weak)), dpl_up_rng_over __attribute__((weak)), dpl_up_row_seen __attribute__((weak));
extern uint32_t dpl_offload_staging __attribute__((weak)), dpl_offload_arena_copy __attribute__((weak)),
                dpl_offload_rebase __attribute__((weak)), dpl_offload_snap_all __attribute__((weak)),
                dpl_offload_viewswap_test __attribute__((weak)), dpl_offload_rebase_rt __attribute__((weak)),
                dpl_offload_arena_skip __attribute__((weak)), dpl_offload_up_incr __attribute__((weak)),
                dpl_offload_up_ranges __attribute__((weak)), dpl_offload_sort_region __attribute__((weak));
int dpl_offload_mode(void) __attribute__((weak));
extern uint32_t dpl_lcpriv_guest __attribute__((weak));   /* R467 (port, 12-16, BA106): dpl_vehloop_par_hle.c, set by dpl_par.c */
typedef struct { uint8_t *b; uint32_t n, cap, count; } snap_ck;   /* a chunk being built: b[0..16) tag, len, format, count */
static uint8_t *ck_put(snap_ck *k, const char *name, uint32_t bytes)   /* an entry; its data area (NULL: no room, left out) */
{
    const uint32_t pad = (bytes + 3u) & ~3u;
    if (k->n + 36u + pad > k->cap) return NULL;
    uint8_t *o = k->b + k->n;
    memset(o, 0, 36u + pad);
    strncpy((char *)o, name, 31);
    memcpy(o + 32, &bytes, 4);
    k->n += 36u + pad; k->count++;
    return o + 36;
}
static void ck_val(snap_ck *k, const char *name, const void *data, uint32_t bytes)
{
    uint8_t *d = ck_put(k, name, bytes);
    if (d && bytes) memcpy(d, data, bytes);
}
static int ck_write(SceUID fd, snap_ck *k, const char *tag)
{
    const uint32_t len = k->n - 8u, fmt = 1u;
    memcpy(k->b, tag, 4); memcpy(k->b + 4, &len, 4); memcpy(k->b + 8, &fmt, 4); memcpy(k->b + 12, &k->count, 4);
    return sceIoWrite(fd, k->b, k->n) == (int)k->n;
}
static int snap_host_chunk(SceUID fd, uint32_t *entries, uint32_t *bytes)   /* 0: a short write */
{
    snap_ck k = { malloc(96u << 10), 16u, 96u << 10, 0u };
    *entries = *bytes = 0;
    if (!k.b) { RLOG("[fail] snapshot: no memory for the HOST chunk (left out)\n"); return 1; }
    if (dpl_arena_span) ck_val(&k, "dpl_arena_span", dpl_arena_span, 12u);
    if (dpl_offload_w18_count && dpl_offload_w18_mat && dpl_offload_w18_get) {
        uint32_t n = dpl_offload_w18_count(), m = 0;
        if (n > 4096u) n = 4096u;
        uint8_t *d = ck_put(&k, "dpl_offload_shadow", 4u + 8u * n);
        if (d) {
            for (uint32_t i = 0; i < n; ++i) {
                uint16_t val = 0;
                const uint32_t mat = dpl_offload_w18_mat(i);
                if (!dpl_offload_w18_get(mat, &val)) continue;
                const uint32_t w[2] = { mat, val };
                memcpy(d + 4u + 8u * m++, w, 8);
            }
            memcpy(d, &m, 4);
        }
    }
    if (dpl_up_dirty) ck_val(&k, "dpl_up_dirty", dpl_up_dirty, 8192u);
    if (dpl_up_rng && &dpl_up_nrng) ck_val(&k, "dpl_up_rng", dpl_up_rng, (dpl_up_nrng < 1024u ? dpl_up_nrng : 1024u) * 8u);
    if (&dpl_up_nrng) ck_val(&k, "dpl_up_nrng", &dpl_up_nrng, 4u);
    if (&dpl_up_rng_over) ck_val(&k, "dpl_up_rng_over", &dpl_up_rng_over, 4u);
    if (&dpl_up_row_seen) ck_val(&k, "dpl_up_row_seen", &dpl_up_row_seen, 4u);
    if (&dpl_lcpriv_guest) { const uint32_t lg = __atomic_load_n(&dpl_lcpriv_guest, __ATOMIC_ACQUIRE); ck_val(&k, "dpl_lcpriv_guest", &lg, 4u); }   /* R467 (BA106) */
    if (dpl_offload_lod_state) {             /* (P2 11-10) */
        static uint32_t lw[1024];
        const uint32_t ln = dpl_offload_lod_state(lw, sizeof lw);
        if (ln) ck_val(&k, "dpl_offload_lod_state", lw, ln);
        else RLOG("[fail] snapshot: dpl_offload_lod_state wants more than %u bytes (left out)\n", (unsigned)sizeof lw);
    }
    const int ok = ck_write(fd, &k, "HOST");
    *entries = k.count; *bytes = k.n;
    free(k.b);
    return ok;
}
static char g_hpre_file[64];                 /* the last snapshot, waiting for its HPRE */
static int g_hpre_pending;
static int g_head_in_handoff;                /* present_game_head is running inside dpl_offload_handoff */
void dpl_render_snapshot_hpre(uint32_t mode, uint32_t slot, uint32_t path, uint32_t sort_region)   /* dpl_offload.c */
{
    if (!g_hpre_pending) return;
    g_hpre_pending = 0;
    static const struct { const char *nm; const uint32_t *v; } sw[] = {
        { "dpl_offload_staging", &dpl_offload_staging }, { "dpl_offload_arena_copy", &dpl_offload_arena_copy },
        { "dpl_offload_rebase", &dpl_offload_rebase }, { "dpl_offload_snap_all", &dpl_offload_snap_all },
        { "dpl_offload_viewswap_test", &dpl_offload_viewswap_test }, { "dpl_offload_rebase_rt", &dpl_offload_rebase_rt },
        { "dpl_offload_arena_skip", &dpl_offload_arena_skip }, { "dpl_offload_up_incr", &dpl_offload_up_incr },
        { "dpl_offload_up_ranges", &dpl_offload_up_ranges } };
    uint8_t buf[1024];
    snap_ck k = { buf, 16u, sizeof buf, 0u };
    for (unsigned i = 0; i < sizeof sw / sizeof sw[0]; ++i) if (sw[i].v) ck_val(&k, sw[i].nm, sw[i].v, 4u);
    const uint32_t pw[4] = { mode, slot, path, sort_region };
    ck_val(&k, "dpl_offload_path", pw, 16u);
    SceUID fd = sceIoOpen(g_hpre_file, SCE_O_WRONLY | SCE_O_APPEND, 0666);
    if (fd < 0) { RLOG("[fail] snapshot: cannot reopen %s for its HPRE chunk (0x%08X)\n", g_hpre_file, (unsigned)fd); return; }
    const int ok = ck_write(fd, &k, "HPRE");
    sceIoClose(fd);
    if (!ok) RLOG("[fail] snapshot: short HPRE write to %s\n", g_hpre_file);
    else RLOG("snapshot: %s HPRE: mode %u slot %u path %u sort_region %u (%u entries)\n", g_hpre_file, mode, slot, path, sort_region, k.count);
}
static void snap_hpre_arm(const char *path)
{
    snprintf(g_hpre_file, sizeof g_hpre_file, "%s", path);
    g_hpre_pending = 1;
    if (!g_head_in_handoff)                  /* no hand-off this frame (mode 0): no prepare */
        dpl_render_snapshot_hpre(dpl_offload_mode ? (uint32_t)dpl_offload_mode() : 0u, 0u, 3u,
                                 &dpl_offload_sort_region ? dpl_offload_sort_region : 0u);
}
#define SNAP_KEEP_FREE_MB 256u             /* gxm36: ux0 space a snapshot must leave free (logs, saves, the shader cache) */
/* gxm36: a file that is never replaced (a snapshot ~80 MB, a DPL_SHOT_AT screenshot ~1.5 MB) is not written when ux0
 * would be left with less than SNAP_KEEP_FREE_MB free: 1 = write it (also when the free space is unknown: a failed query
 * proves nothing, and a short write is a [fail] of its own), 0 = not taken, with a [fail] line. Nothing is deleted. */
static int ux0_room(uint64_t need, const char *what, const char *files)
{
    SceIoDevInfo di;
    memset(&di, 0, sizeof di);
    const uint64_t keep = (uint64_t)SNAP_KEEP_FREE_MB << 20;
    const int r = sceIoDevctl("ux0:", 0x3001, NULL, 0, &di, (int)sizeof di);
    if (r < 0) {
        RLOG("[fail] %s: ux0's free space is unknown (sceIoDevctl 0x%08X); writing it anyway\n", what, (unsigned)r);
        return 1;
    }
    if (di.free_size >= 0 && (uint64_t)di.free_size >= need + keep) return 1;
    RLOG("[fail] %s: NOT TAKEN - ux0 has %u MB free, a %s needs %u MB and %u MB must stay free "
         "(delete or pull the old ux0:data/DPLVita/%s)\n", what, (unsigned)((uint64_t)(di.free_size < 0 ? 0 : di.free_size) >> 20),
         what, (unsigned)((need + (1u << 20) - 1u) >> 20), SNAP_KEEP_FREE_MB, files);
    return 0;
}
/* gxm37: the DPL_SHOT_AT frame (exec_present, render thread; shot_at_due above) */
static void shot_at_write(uint32_t present, const uint32_t *pp)
{
    if (!ux0_room(54u + 3ull * DISP_W * DISP_H, "screenshot", "shot_p*.bmp")) return;
    uint32_t size;
    uint8_t *bmp = shot_bmp(&size);
    if (!bmp) { RLOG("[fail] screenshot: no memory (Present %u)\n", present); return; }
    char path[64];
    SceIoStat st;
    unsigned k = 0;
    do snprintf(path, sizeof path, "ux0:data/DPLVita/shot_p%u_%u.bmp", present, ++k); while (sceIoGetstat(path, &st) >= 0);
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) { RLOG("[fail] screenshot: can't create %s (0x%08X)\n", path, (unsigned)fd); return; }
    const int w = sceIoWrite(fd, bmp, size);
    sceIoClose(fd);
    if (w != (int)size) { RLOG("[fail] screenshot: short write to %s (%d of %u bytes)\n", path, w, size); return; }
    extern uint32_t dpl_pad_frame __attribute__((weak));   /* vita/xk_os_vita_dpl.c: for the log only (it may be a frame on) */
    char sc[48];
    if (pp[1] == 2u) snprintf(sc, sizeof sc, "drawn at %ux%u (render scale)", pp[2], pp[3]);
    else snprintf(sc, sizeof sc, "drawn at full size");
    RLOG("screenshot: %s (Present %u, pad frame %u at the write; %s)\n", path, present,
         &dpl_pad_frame ? __atomic_load_n(&dpl_pad_frame, __ATOMIC_RELAXED) : 0u, sc);
}
static void mem_snapshot(void)
{
    static unsigned n;
    char path[64];
    SceIoStat st;
    uint32_t arena = (xk_mem_arena_size() + 0xFFFu) & ~0xFFFu;
    /* gxm36: a snapshot is ~80 MB and never replaces an older one (R443 filled ux0 with 15+): need = the page table
     * (4 MB) + the arena + 2 MB for the header and the HOST / HPRE chunks; ux0_room (above) */
    if (!ux0_room((4ull << 20) + arena + (2ull << 20), "snapshot", "snap*.bin")) return;
    do snprintf(path, sizeof path, "ux0:data/DPLVita/snap%u.bin", ++n); while (sceIoGetstat(path, &st) >= 0);   /* r390: never over an older one */
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) { RLOG("[fail] snapshot: cannot create %s (0x%08X)\n", path, fd); return; }
    uint32_t hd[16] = { 0x4E534C50u, 0x3150414Eu, 1u, g_frame, arena, xk_mem_image_lo(), xk_mem_image_hi(),
                        xk_mem_image_arena_offset(), 1u << 20 };
    memcpy(hd, "DPLSNAP1", 8);
    uint64_t t0 = sceKernelGetProcessTimeWide();
    int ok = sceIoWrite(fd, hd, sizeof hd) == (int)sizeof hd;
    for (uint32_t o = 0; ok && o < (4u << 20); o += 1u << 20) ok = sceIoWrite(fd, (uint8_t *)g_xpt + o, 1u << 20) == (int)(1u << 20);
    for (uint32_t o = 0; ok && o < arena; o += 1u << 20) {
        uint32_t len = arena - o < (1u << 20) ? arena - o : 1u << 20;
        ok = sceIoWrite(fd, g_xram + o, len) == (int)len;
    }
    uint32_t hn = 0, hb = 0;
    if (ok) ok = snap_host_chunk(fd, &hn, &hb);   /* r418: the "HOST" chunk (above) */
    sceIoClose(fd);
    if (!ok) { RLOG("[fail] snapshot: short write to %s\n", path); return; }
    RLOG("snapshot: %s (frame %u, page table 4 MB + arena %u MB + HOST %u entries %u bytes, %.1f s)\n", path, g_frame, arena >> 20,
         hn, hb, (double)(sceKernelGetProcessTimeWide() - t0) / 1e6);
    snap_hpre_arm(path);                     /* r418: "HPRE" now (no hand-off) or at dpl_offload.c's decision */
}
static void mem_dump(const char *spec)
{
    static unsigned n;
    n++;
    if (!strncmp(spec, "spool", 5)) {
        uint32_t sm = X_M32(0x339A38u);
        if (sm) { mem_dump_one(n, sm, 0x18000u); mem_dump_one(n, X_M32(sm + 0x12ECCu), 0x6000u); }
        return;
    }
    for (const char *q = spec; *q;) {
        char *e;
        uint32_t a = (uint32_t)strtoul(q, &e, 16);
        if (e == q || *e != ':') break;
        uint32_t len = (uint32_t)strtoul(e + 1, &e, 16);
        mem_dump_one(n, a, len);
        if (*e != ',') break;
        q = e + 1;
    }
}

/* The city streamer, [0x339A38] (tick 0x1B4CF0, once a game frame; decomp of 0x1B7350 / 0x1BAB40 / 0x1B1FB0..):
 * the manager's state (+0x12E80), plan counter (+0x176DC: a full plan when 0, every 8th tick) and last result
 * (+0x176D8); its six load slots (+0x4F30, 0x2538 each): state +0x10 (0 idle, 1 reading, 2 waiting for its
 * buffers +0x2528 / +0x252C, 3 processing while +0x20D8, 4 finishing, 5..7 unloading); the planner
 * ([+0x12ECC]): state +0x5CB4, region entries +0x404 (count +0x454, at most 20), "late" (+0x5DB8: a needed
 * region's load won't finish in time, from +0x5DBC on). Per entry: loaded word +8 (L), state +0x28 (6 =
 * resident), size +0x1E (2 KB sectors), load time +0x14 (else estimated: 2.1 MB/s + 0.5 s), flag +0x3F (*). */
static void spool_state(char *o, unsigned cap)
{
#define SP_OK(a) ((a) >= 0x80000000u && (a) < 0x84000000u)
    unsigned n = 0;
    o[0] = 0;
    uint32_t sm = X_M32(0x339A38u);
    if (!SP_OK(sm)) { snprintf(o, cap, "no spool manager (%08X)", sm); return; }
    n += (unsigned)snprintf(o + n, cap - n, "manager %08X state %u counter %u result %u | slots", sm, X_M32(sm + 0x12E80u),
                            X_M32(sm + 0x176DCu), X_M32(sm + 0x176D8u));
    for (unsigned i = 0; i < 6 && n + 64 < cap; ++i) {
        uint32_t s = sm + 0x4F30u + i * 0x2538u;
        n += (unsigned)snprintf(o + n, cap - n, " %u:%u%s%s%s", i, X_M32(s + 0x10u), X_M32(s + 0x2528u) ? "a" : "", X_M32(s + 0x252Cu) ? "b" : "",
                                X_M32(s + 0x20D8u) ? "p" : "");
    }
    uint32_t pl = X_M32(sm + 0x12ECCu);
    if (!SP_OK(pl)) return;
    uint32_t cnt = X_M32(pl + 0x454u);
    n += (unsigned)snprintf(o + n, cap - n, " | planner state %u entries %u (sorted %u) late %u from %d:", X_M32(pl + 0x5CB4u), cnt,
                            X_M32(pl + 0x400u), X_M8(pl + 0x5DB8u), (int)X_M32(pl + 0x5DBCu));
    for (unsigned i = 0; i < cnt && i < 20 && n + 48 < cap; ++i) {
        uint32_t e = X_M32(pl + 0x404u + i * 4u);
        if (!SP_OK(e)) { n += (unsigned)snprintf(o + n, cap - n, " %08X?", e); continue; }
        float t = *(const float *)X_G(e + 0x14u);
        n += (unsigned)snprintf(o + n, cap - n, " %08X:%c%u/%uK/%.2fs%s", e, X_M32(e + 8u) ? 'L' : '-', X_M32(e + 0x28u),
                                (unsigned)X_M16(e + 0x1Eu) * 2u, (double)t, X_M8(e + 0x3Fu) ? "*" : "");
    }
#undef SP_OK
}

/* The streamer's grid (decomp session, static): planner P = [0x339A34]; 15 x 15 cells of 768 units from the origin
 * x [P+0x5D98], z [P+0x5D9C] (z inverted): cx = floor((x - ox) / 768), cz = floor((oz - z) / 768). Region record
 * R = P + 0xD48 + (cx * 15 + cz) * 0x48: +0x10 "needed in" seconds (1e30 none), +0x20 int16 slot (-1 none),
 * +0x28 state (6 = to load: the planner requests only those), +0x3E type (3 skipped), +0x40 listed. Viewpoints
 * P+0x5C5C[] (count +0x5C58, primary +0x5CAC): previous x z +8 / +0xC, current +0x10 / +0x14, time offset +0x18,
 * divisor +0x1C (63), active +0x2C; moved only by the follower F = [0x339BE0] (F+4 its target). The plan marks
 * the 5 x 5 cells around each viewpoint needed (in distance / 63 s), lists them at P+0xBBC (count +0xD3C),
 * requests P+0xD40. Printed against the LOD camera ([0x39BEC0] x, [0x39BEC8] z): a viewpoint that isn't where
 * the car is leaves the ground under it unrequested. */
static int grid_cell(uint32_t P, float x, float z, int *cx, int *cz)
{
    float ox = *(const float *)X_G(P + 0x5D98u), oz = *(const float *)X_G(P + 0x5D9Cu);
    *cx = (int)floorf((x - ox) / 768.0f); *cz = (int)floorf((oz - z) / 768.0f);
    return *cx >= 0 && *cx < 15 && *cz >= 0 && *cz < 15;
}
static unsigned grid_rec(char *o, unsigned cap, uint32_t P, int cx, int cz)
{
    uint32_t R = P + 0xD48u + (uint32_t)(cx * 15 + cz) * 0x48u;
    float need = *(const float *)X_G(R + 0x10u);
    return (unsigned)snprintf(o, cap, "(%d,%d) st %u slot %d need %s%.1f type %u%s", cx, cz, X_M32(R + 0x28u), (int)(int16_t)X_M16(R + 0x20u),
                              need > 1e28f ? ">" : "", need > 1e28f ? 0.0 : (double)need, X_M8(R + 0x3Eu), X_M8(R + 0x40u) ? " listed" : "");
}
static void grid_state(char *o, unsigned cap, int full)
{
#define GS_OK(a) ((a) >= 0x80000000u && (a) < 0x84000000u)
    unsigned n = 0;
    o[0] = 0;
    uint32_t P = X_M32(0x339A34u);
    if (!GS_OK(P)) { snprintf(o, cap, "no planner (%08X)", P); return; }
    float camx = *(const float *)X_G(0x39BEC0u), camz = *(const float *)X_G(0x39BEC8u);
    int cx, cz, in = grid_cell(P, camx, camz, &cx, &cz);
    n += (unsigned)snprintf(o + n, cap - n, "camera %.0f %.0f cell (%d,%d)%s; origin %.0f %.0f", (double)camx, (double)camz, cx, cz, in ? "" : " OUTSIDE",
                            (double)*(const float *)X_G(P + 0x5D98u), (double)*(const float *)X_G(P + 0x5D9Cu));
    uint32_t F = X_M32(0x339BE0u);
    n += (unsigned)snprintf(o + n, cap - n, "; follower %08X target %08X", F, GS_OK(F) ? X_M32(F + 4u) : 0u);
    uint32_t nv = X_M32(P + 0x5C58u), prim = X_M32(P + 0x5CACu);
    n += (unsigned)snprintf(o + n, cap - n, "; viewpoints %u:", nv);
    for (uint32_t i = 0; i < nv && i < 8 && n + 120 < cap; ++i) {
        uint32_t v = X_M32(P + 0x5C5Cu + i * 4u);
        if (!GS_OK(v)) { n += (unsigned)snprintf(o + n, cap - n, " %08X?", v); continue; }
        float x = *(const float *)X_G(v + 0x10u), z = *(const float *)X_G(v + 0x14u), px = *(const float *)X_G(v + 8u), pz = *(const float *)X_G(v + 0xCu);
        int vx, vz; grid_cell(P, x, z, &vx, &vz);
        n += (unsigned)snprintf(o + n, cap - n, " %s%08X at %.0f %.0f (%d,%d) prev %.0f %.0f div %.0f off %.2f active %u%s", v == prim ? "*" : "", v,
                                (double)x, (double)z, vx, vz, (double)px, (double)pz, (double)*(const float *)X_G(v + 0x1Cu),
                                (double)*(const float *)X_G(v + 0x18u), X_M8(v + 0x2Cu), GS_OK(F) && X_M32(F) == v ? " (follower's)" : "");
    }
    uint32_t nl = X_M32(P + 0xD3Cu), req = X_M32(P + 0xD40u);
    n += (unsigned)snprintf(o + n, cap - n, "; needed %u, requesting ", nl);
    if (GS_OK(req) && req >= P + 0xD48u && req < P + 0xD48u + 225u * 0x48u) {
        uint32_t k = (req - P - 0xD48u) / 0x48u; n += (unsigned)snprintf(o + n, cap - n, "(%u,%u)", k / 15u, k % 15u);
    } else n += (unsigned)snprintf(o + n, cap - n, "%08X", req);
    n += (unsigned)snprintf(o + n, cap - n, "; in slots:");
    for (unsigned k = 0; k < 225 && n + 24 < cap; ++k) {
        uint32_t R = P + 0xD48u + k * 0x48u;
        int s = (int)(int16_t)X_M16(R + 0x20u);
        if (s != -1) n += (unsigned)snprintf(o + n, cap - n, " %d=(%u,%u)/%u", s, k / 15u, k % 15u, X_M32(R + 0x28u));
    }
    if (!full) return;
    n += (unsigned)snprintf(o + n, cap - n, "\n  needed list:");
    for (uint32_t i = 0; i < nl && i < 40 && n + 24 < cap; ++i) {
        uint32_t R = X_M32(P + 0xBBCu + i * 4u);
        if (R < P + 0xD48u || R >= P + 0xD48u + 225u * 0x48u) { n += (unsigned)snprintf(o + n, cap - n, " %08X", R); continue; }
        uint32_t k = (R - P - 0xD48u) / 0x48u;
        n += (unsigned)snprintf(o + n, cap - n, " (%u,%u)/%u/%.1f", k / 15u, k % 15u, X_M32(R + 0x28u), (double)*(const float *)X_G(R + 0x10u));
    }
    if (in) for (int dz = -2; dz <= 2; ++dz) {
        n += (unsigned)snprintf(o + n, cap - n, "\n  around the camera:");
        for (int dx = -2; dx <= 2 && n + 80 < cap; ++dx) {
            int x = cx + dx, z = cz + dz;
            if (x < 0 || x > 14 || z < 0 || z > 14) { n += (unsigned)snprintf(o + n, cap - n, " | -"); continue; }
            n += (unsigned)snprintf(o + n, cap - n, " | ");
            n += grid_rec(o + n, cap - n, P, x, z);
        }
    }
#undef GS_OK
}

static void census_finish(unsigned frame)
{
    {   /* the full-detail budget counter at the end of the frame (census start shows the beginning) */
        uint32_t a = X_M32(0x339C10u), b = a ? X_M32(a + 8u) : 0;
        cz("full-detail counter at end %u\n", b ? X_M32(b + 0x7BCu) : 0xFFFFFFFFu);
    }
    cz("vertex programs this frame (back buffer draws): latched = resident %u, latched stale %u%s, resident gone %u, "
       "not direct %u\n", g_vsl_f[0], g_vsl_f[1], g_vsfix ? " (drawn with the resident one: vsfix=1)" : "", g_vsl_f[2], g_vsl_f[3]);
    g_census_on = 0;
    char path[64];
    snprintf(path, sizeof path, "ux0:data/DPLVita/%s.txt", g_census_name);   /* gxm38: census.txt or census_<k>.txt */
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) { RLOG("census: can't write %s.txt (0x%08X)\n", g_census_name, (unsigned)fd); return; }
    sceIoWrite(fd, g_cbuf, g_cbuf_n);
    sceIoClose(fd);
    RLOG("census: frame %u, %u draws, %u KB -> %s.txt%s\n", frame, g_census_n, g_cbuf_n >> 10, g_census_name,
         g_cbuf_n >= CBUF_CAP - 1 ? " (full: cut short)" : "");
}

static uint64_t g_pt_total, g_pt_free, g_pt_misc;   /* xd3d_r_present: whole call, gpu_free_due, trigger + fail report */
static uint64_t g_rt_frame_wait_us;          /* the game's thread waiting for the render thread's previous frame */
/* gxm34: the same wait, never reset (the port's HITCH LOG reads it; g_rt_frame_wait_us is zeroed by the 5 s line).
 * Written by the game's thread only; read it with __atomic_load_n (a 64-bit store/load is ldrexd/strexd here). */
uint64_t dpl_render_frame_wait_cum_us;
/* The frame onto the screen (vitaGL's thread) */
/* The 4:3 picture pillarboxed (DPL_ASPECT=43, letterbox crop off): the side bars cleared to black before the
 * frame is shown. GXM does not clip to the viewport sideways, so what the game's camera sees past the 4:3 edges
 * (the NV2A clips it) was drawn into the bars. */
static void border_bars(void)
{
    if (g_ox0 <= 0 || g_crop) return;
    glEnable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glScissor(0, 0, g_ox0, DISP_H);
    glClear(GL_COLOR_BUFFER_BIT);
    glScissor(DISP_W - g_ox0, 0, g_ox0, DISP_H);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    g_sc_on = 0;                              /* the scissor cache (sc_rect) */
    gs_invalidate();
}

/* DPL_FBO: the game's frame onto the screen - one quad sampling the 640x480 target, into the 4:3 area
 * (DPL_ASPECT=43) or the whole screen; with the letterbox crop on and a letterboxed frame (pl[1..3]), the band
 * the game drew in (rows pl[2] .. pl[2] + pl[3]) fills the screen. The target is drawn with the display's
 * row order (guest row 0 at the top), so the band's top row is v = 1 - y / height - turned over (the default;
 * DPL_FBO_FLIP=0 not): with HAVE_UNFLIPPED_FBOS the target reads the other way up (seen on the console). */
static void present_frame(const uint32_t *pl)
{
    static GLuint prog; static GLint u_tex = -1; static float *vb; static unsigned vi; static int flip = -1;
    if (flip < 0) { const char *e = getenv("DPL_FBO_FLIP"); flip = !(e && atoi(e) == 0); }
    if (!prog) {
        static const char vs[] =
            "void main(float2 pos : POSITION, float2 uv : TEXCOORD0, out float4 opos : POSITION, out float2 ouv : TEXCOORD0)\n"
            "{ opos = float4(pos, 0.5, 1.0); ouv = uv; }\n";
        static const char fs[] =
            "float4 main(float2 uv : TEXCOORD0, uniform sampler2D tex) : COLOR { return float4(tex2D(tex, uv).rgb, 1.0); }\n";
        GLuint v = compile(GL_CG_VERTEX_SHADER_EXT, vs, "present vs"), f = compile(GL_CG_FRAGMENT_SHADER_EXT, fs, "present fs");
        if (!v || !f) { g_fbo_on = 0; RLOG("present shaders failed: drawing to the display directly from now on\n"); return; }
        prog = glCreateProgram();
        glAttachShader(prog, v); glAttachShader(prog, f);
        glBindAttribLocation(prog, 0, "pos"); glBindAttribLocation(prog, 1, "uv");
        glLinkProgram(prog);
        u_tex = glGetUniformLocation(prog, "tex");
        vb = (float *)gpu_alloc(4u * 16u * 16u);       /* 4 vertices x (pos, uv), a ring of 4 frames' */
    }
    if (!vb) return;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    sc_off(); glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, DISP_W, DISP_H);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    float y0 = 0.0f, y1 = (float)g_th, u1 = 1.0f;
    int dx = 0, dw = DISP_W;
    if (pl[1] == 2 && pl[2] && pl[3]) { u1 = (float)pl[2] / (float)g_tw; y1 = (float)pl[3]; }   /* the render scale: the part drawn, stretched */
    else if (pl[1] && pl[3]) { y0 = (float)pl[2]; y1 = (float)(pl[2] + pl[3]); }   /* the letterbox band, whole screen */
    else if (g_aspect43 && !g_native) { dw = DISP_H * 4 / 3; dx = (DISP_W - dw) / 2; }
    glViewport(dx, 0, dw, DISP_H);
    float vt = 1.0f - y0 / (float)g_th, vbm = 1.0f - y1 / (float)g_th;
    if (flip) { vt = 1.0f - vt; vbm = 1.0f - vbm; }
    float *q = vb + (size_t)(vi++ & 3u) * 16u;
    const float v[16] = { -1, -1, 0, vbm,   1, -1, u1, vbm,   -1, 1, 0, vt,   1, 1, u1, vt };
    memcpy(q, v, sizeof v);
    glUseProgram(prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_fbo_tex);
    if (g_glr_fbo_sampled) {                  /* gxm31: a chain draw set its sampler (exec_tex): linear, clamped again */
        SceGxmTexture *gx_ = vglGetGxmTexture(GL_TEXTURE_2D);
        if (gx_) {
            sceGxmTextureSetMinFilter(gx_, SCE_GXM_TEXTURE_FILTER_LINEAR); sceGxmTextureSetMagFilter(gx_, SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetUAddrMode(gx_, SCE_GXM_TEXTURE_ADDR_CLAMP); sceGxmTextureSetVAddrMode(gx_, SCE_GXM_TEXTURE_ADDR_CLAMP);
        }
        g_glr_fbo_sampled = 0;
    }
    if (u_tex >= 0) glUniform1i(u_tex, 0);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo_attr[0]);
    vglBufferData(GL_ARRAY_BUFFER, q);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (const void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (const void *)8);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

/* gxm93 WET ROAD: the shown part of the game's frame into the small copy, before present_frame (the same corners as its quad, so the copy = the screen). One quad,
 * 8 linear taps = a 4x8 texel box. The render thread; exec_present sends every state again after it (gs_invalidate) */
static void wet_copy(const uint32_t *pl)
{
    static GLuint progs[2]; static GLint us_tex[2], us_st[2], us_wv[2]; static float *vb; static unsigned vi;
    const unsigned nw = !g_wet_olds;               /* gxm97: 1 the angle, the fade, the strength and the second sample are in the copy; 0 R479's plain copy */
    if (g_wet_bad) return;
    wet_make();
    if (g_wet_bad) return;
    if (!progs[nw]) {
        static const char vs[] =
            "void main(float2 pos : POSITION, float2 uv : TEXCOORD0, out float4 opos : POSITION, out float2 ouv : TEXCOORD0)\n"
            "{ opos = float4(pos, 0.5, 1.0); ouv = uv; }\n";
        static const char vs2[] =
            "void main(float2 pos : POSITION, float2 uv : TEXCOORD0, out float4 opos : POSITION, out float2 ouv : TEXCOORD0, out float2 oov : TEXCOORD1)\n"
            "{ opos = float4(pos, 0.5, 1.0); ouv = uv; oov = float2(0.5 - 0.5 * pos.y, 0.0); }\n";
        /* st: a source texel, the second sample's step up and the shown picture's first row; wv: view_take's table. ov.x = the row, 0 at the top */
        static const char fs2[] =
            "float4 main(float2 uv : TEXCOORD0, float2 ov : TEXCOORD1, uniform sampler2D tex, uniform float4 st, uniform float4 wv) : COLOR\n"
            "{\n"
            "    float3 s = tex2D(tex, uv + float2(-st.x, -3.0 * st.y)).rgb + tex2D(tex, uv + float2(st.x, -3.0 * st.y)).rgb\n"
            "             + tex2D(tex, uv + float2(-st.x, -st.y)).rgb + tex2D(tex, uv + float2(st.x, -st.y)).rgb\n"
            "             + tex2D(tex, uv + float2(-st.x, st.y)).rgb + tex2D(tex, uv + float2(st.x, st.y)).rgb\n"
            "             + tex2D(tex, uv + float2(-st.x, 3.0 * st.y)).rgb + tex2D(tex, uv + float2(st.x, 3.0 * st.y)).rgb;\n"
            "    float2 up = float2(uv.x, max(uv.y - st.z, st.w));\n"
            "    float3 h = tex2D(tex, up + float2(-st.x, -2.0 * st.y)).rgb + tex2D(tex, up + float2(st.x, -2.0 * st.y)).rgb\n"
            "             + tex2D(tex, up + float2(-st.x, 2.0 * st.y)).rgb + tex2D(tex, up + float2(st.x, 2.0 * st.y)).rgb;\n"
            "    float k = saturate(ov.x * 12.0 - 0.047) * saturate(1.1 - 1.2 * max((1.0 - 2.0 * ov.x - wv.x) * wv.y, 0.0)) * wv.z;\n"
            "    return float4((s * 0.075 + h * 0.1) * k, 1.0);\n"
            "}\n";
        static const char fs[] =
            "float4 main(float2 uv : TEXCOORD0, uniform sampler2D tex, uniform float4 st) : COLOR\n"
            "{\n"
            "    float3 s = tex2D(tex, uv + float2(-st.x, -3.0 * st.y)).rgb + tex2D(tex, uv + float2(st.x, -3.0 * st.y)).rgb\n"
            "             + tex2D(tex, uv + float2(-st.x, -st.y)).rgb + tex2D(tex, uv + float2(st.x, -st.y)).rgb\n"
            "             + tex2D(tex, uv + float2(-st.x, st.y)).rgb + tex2D(tex, uv + float2(st.x, st.y)).rgb\n"
            "             + tex2D(tex, uv + float2(-st.x, 3.0 * st.y)).rgb + tex2D(tex, uv + float2(st.x, 3.0 * st.y)).rgb;\n"
            "    return float4(s * 0.125, 1.0);\n"
            "}\n";
        static fxsh_t sh[2];
        if (!fx_shaders(&sh[nw], nw ? vs2 : vs, nw ? fs2 : fs, "ROAD REFLECTIONS")) return;   /* port: the road reads the copy as it is (black at first) */
        GLuint v = compile(GL_CG_VERTEX_SHADER_EXT, nw ? vs2 : vs, "wet road vs"), f = compile(GL_CG_FRAGMENT_SHADER_EXT, nw ? fs2 : fs, "wet road fs"), prog;
        if (!v || !f) { g_wet_bad = 1; RLOG("[fail] ROAD REFLECTIONS: the copy's shaders did not compile: the road reflects nothing new\n"); return; }
        prog = glCreateProgram();
        glAttachShader(prog, v); glAttachShader(prog, f);
        glBindAttribLocation(prog, 0, "pos"); glBindAttribLocation(prog, 1, "uv");
        glLinkProgram(prog);
        progs[nw] = prog; us_tex[nw] = glGetUniformLocation(prog, "tex"); us_st[nw] = glGetUniformLocation(prog, "st"); us_wv[nw] = nw ? glGetUniformLocation(prog, "wv") : -1;
        if (nw && us_wv[nw] < 0) RLOG("[fail] ROAD REFLECTIONS: the copy's shader has no angle table\n");
        if (!vb) vb = (float *)gpu_alloc(4u * 16u * 16u);       /* a ring of 4 frames' corners */
        if (!vb) { g_wet_bad = 1; RLOG("[fail] ROAD REFLECTIONS: no memory for the copy's corners\n"); return; }
    }
    static int flip = -1;                          /* as present_frame */
    if (flip < 0) { const char *e = getenv("DPL_FBO_FLIP"); flip = !(e && atoi(e) == 0); }
    float y0 = 0.0f, y1 = (float)g_th, u1 = 1.0f;
    if (pl[1] == 2 && pl[2] && pl[3]) { u1 = (float)pl[2] / (float)g_tw; y1 = (float)pl[3]; }
    else if (pl[1] && pl[3]) { y0 = (float)pl[2]; y1 = (float)(pl[2] + pl[3]); }
    float vt = 1.0f - y0 / (float)g_th, vbm = 1.0f - y1 / (float)g_th;
    if (flip) { vt = 1.0f - vt; vbm = 1.0f - vbm; }
    float *q = vb + (size_t)(vi++ & 3u) * 16u;
    const float v[16] = { -1, -1, 0, vbm,   1, -1, u1, vbm,   -1, 1, 0, vt,   1, 1, u1, vt };
    memcpy(q, v, sizeof v);
    glBindFramebuffer(GL_FRAMEBUFFER, g_wet_fbo);
    sc_off(); glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, WET_W, WET_H);
    glUseProgram(progs[nw]);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_fbo_tex);
    if (us_tex[nw] >= 0) glUniform1i(us_tex[nw], 0);
    if (us_st[nw] >= 0) glUniform4f(us_st[nw], 1.0f / (float)g_tw, 1.0f / (float)g_th, 0.06f * (vbm - vt), vbm > vt ? vt + 0.5f / (float)g_th : -10.0f);
    if (us_wv[nw] >= 0) glUniform4f(us_wv[nw], g_view_ak[0], g_view_ak[1], g_view_ak[2] * (dpl_road_str ? 1.0f : 0.5f), 0.0f);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo_attr[0]);
    vglBufferData(GL_ARRAY_BUFFER, q);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (const void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (const void *)8);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    g_wet_copies++; g_wet_has = 1;
}

#define CARENV_PART 3
#include "gxm/carenv.inc"                  /* port (12-26) CAR REFLECTIONS: the frame's small copy */
#define OWN_PART 2
#include "gxm/ownfx.inc"                   /* gxm108: the passes, the copy to the display */

/* ---- the port's text: the options menu and the frame-rate line (dpl_menu.c) ------------------------------ *
 * Xita's 8x8 dashboard font (uppercase) in a 128x64 alpha atlas, a quad a glyph, drawn over the shown frame on
 * the render thread; glyph 95 (DEL) is made solid for the panels behind the text. */
#define font dpl_font8
#include "dashboard/font.h"
#undef font
#define TXT_MAXQ 2600
static GLuint g_txt_prog, g_txt_tex;
static GLint g_txt_u = -1;
static float *g_txt_vb, *g_txt_q;
static uint16_t *g_txt_ib;
static unsigned g_txt_slot, g_txt_n;
static int g_txt_ok = -1;
static const float k_txt_rgba[DPL_TXT_COLOURS][4] = {
    { 1, 1, 1, 1 }, { 1, 0.85f, 0.2f, 1 }, { 0.45f, 0.85f, 1, 1 }, { 0.6f, 0.6f, 0.6f, 1 },
    { 0.4f, 1, 0.4f, 1 }, { 1, 0.4f, 0.4f, 1 }, { 1, 0.6f, 0.2f, 1 } };
static int text_init(void)
{
    if (g_txt_ok >= 0) return g_txt_ok;
    g_txt_ok = 0;
    static const char vs[] =
        "void main(float2 pos : POSITION, float2 uv : TEXCOORD0, float4 col : COLOR, out float4 opos : POSITION,\n"
        "          out float2 ouv : TEXCOORD0, out float4 ocol : COLOR)\n"
        "{ opos = float4(pos, 0.5, 1.0); ouv = uv; ocol = col; }\n";
    static const char fs[] =
        "float4 main(float2 uv : TEXCOORD0, float4 col : COLOR, uniform sampler2D tex) : COLOR\n"
        "{ return float4(col.rgb, col.a * tex2D(tex, uv).a); }\n";
    GLuint v = compile(GL_CG_VERTEX_SHADER_EXT, vs, "text vs"), f = compile(GL_CG_FRAGMENT_SHADER_EXT, fs, "text fs");
    if (!v || !f) { RLOG("text shaders failed: no menu text\n"); return 0; }
    g_txt_prog = glCreateProgram();
    glAttachShader(g_txt_prog, v); glAttachShader(g_txt_prog, f);
    glBindAttribLocation(g_txt_prog, 0, "pos"); glBindAttribLocation(g_txt_prog, 1, "uv"); glBindAttribLocation(g_txt_prog, 2, "col");
    glLinkProgram(g_txt_prog);
    g_txt_u = glGetUniformLocation(g_txt_prog, "tex");
    static uint8_t px[64][128][4];
    for (int g = 0; g < 96; ++g)
        for (int r = 0; r < 8; ++r)
            for (int c = 0; c < 8; ++c) {
                uint8_t *o = px[(g / 16) * 8 + r][(g % 16) * 8 + c];
                o[0] = o[1] = o[2] = 255;
                o[3] = g == 95 || ((dpl_font8[g][r] >> (7 - c)) & 1) ? 255 : 0;
            }
    glGenTextures(1, &g_txt_tex);
    glBindTexture(GL_TEXTURE_2D, g_txt_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 128, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    g_txt_vb = (float *)gpu_alloc_tex(3u * TXT_MAXQ * 4u * 32u);   /* 3 frames' quads: the GPU reads them later. gxm22: CDRAM first (written only): with SHOW FRAME RATE off this runs at the first menu open, when the vertex cache may have filled the RAM */
    g_txt_ib = (uint16_t *)malloc(TXT_MAXQ * 6u * sizeof *g_txt_ib);
    if (!g_txt_vb || !g_txt_ib) { RLOG("text: no memory\n"); return 0; }
    for (unsigned q = 0; q < TXT_MAXQ; ++q) {
        uint16_t b = (uint16_t)(q * 4u), *o = g_txt_ib + q * 6u;
        o[0] = b; o[1] = (uint16_t)(b + 1); o[2] = (uint16_t)(b + 2); o[3] = (uint16_t)(b + 2); o[4] = (uint16_t)(b + 1); o[5] = (uint16_t)(b + 3);
    }
    g_txt_ok = 1;
    return 1;
}
/* a quad in screen pixels (y down): glyph g of the atlas, or the solid one (95) for a panel */
static void txt_quad(float x0, float y0, float x1, float y1, int g, const float *c)
{
    if (g_txt_n >= TXT_MAXQ) return;
    float u0 = (float)(g % 16) * 8.0f / 128.0f, v0 = (float)(g / 16) * 8.0f / 64.0f, u1 = u0 + 8.0f / 128.0f, v1 = v0 + 8.0f / 64.0f;
    if (g == 95) { u0 = u1 = u0 + 4.0f / 128.0f; v0 = v1 = v0 + 4.0f / 64.0f; }
    float X0 = x0 / (DISP_W / 2.0f) - 1.0f, X1 = x1 / (DISP_W / 2.0f) - 1.0f;
    float Y0 = 1.0f - y0 / (DISP_H / 2.0f), Y1 = 1.0f - y1 / (DISP_H / 2.0f);
    const float vx[4][4] = { { X0, Y0, u0, v0 }, { X1, Y0, u1, v0 }, { X0, Y1, u0, v1 }, { X1, Y1, u1, v1 } };
    float *o = g_txt_q + (size_t)g_txt_n * 32u;
    for (int k = 0; k < 4; ++k, o += 8) { memcpy(o, vx[k], 16); memcpy(o + 4, c, 16); }
    g_txt_n++;
}
/* items over what is bound (the display): panel 1 a dark panel behind the whole menu, 2 one behind each item */
static void txt_items(const dpl_text_item *it, unsigned n, int panel)
{
    if (!text_init()) return;
    g_txt_q = g_txt_vb + (size_t)(g_txt_slot++ % 3u) * TXT_MAXQ * 32u;
    g_txt_n = 0;
    static const float shade[4] = { 0.0f, 0.0f, 0.0f, 0.78f };
    if (panel == 1) txt_quad(24, 16, DISP_W - 24, DISP_H - 16, 95, shade);
    for (unsigned i = 0; i < n; ++i) {
        const dpl_text_item *t = &it[i];
        float s = 8.0f * (float)(t->scale ? t->scale : 1), x = t->x;
        const float *c = k_txt_rgba[t->colour < DPL_TXT_COLOURS ? t->colour : 0];
        if (panel == 2) txt_quad(x - 4, t->y - 3, x + s * (float)strlen(t->text) + 4, t->y + s + 3, 95, shade);
        for (const char *p = t->text; *p; ++p, x += s) {
            int ch = (unsigned char)*p;
            if (ch >= 'a' && ch <= 'z') ch -= 32;
            if (ch > 32 && ch < 127) txt_quad(x, t->y, x + s, t->y + s, ch - 32, c);
        }
    }
    if (!g_txt_n) return;
    sc_off(); glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND); glBlendEquation(GL_FUNC_ADD); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, DISP_W, DISP_H);
    glUseProgram(g_txt_prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_txt_tex);
    if (g_txt_u >= 0) glUniform1i(g_txt_u, 0);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo_attr[0]);
    vglBufferData(GL_ARRAY_BUFFER, g_txt_q);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 32, (const void *)0);
    glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 32, (const void *)8);
    glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, 32, (const void *)16);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glDrawElements(GL_TRIANGLES, (GLsizei)(g_txt_n * 6u), GL_UNSIGNED_SHORT, g_txt_ib);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glDisableVertexAttribArray(2);
    glDisable(GL_BLEND);
}
/* gxm86 MENU FRAME RATE: xgl_core.c's (every eboot links it): the row's 60 / 30, the swap's menu flag, the 5 s counts */
extern int dpl_menu_fps, xgl_swap_menu;
void xgl_menu_fps_take(unsigned out[4]);
#define OSD_BYTES 128u
static char g_osd_text[OSD_BYTES];             /* game thread (dpl_render_osd), copied into each present */
static uint32_t g_last_pp[4];                  /* the last present's crop words: the menu shows that frame again */
static float g_rate_fps, g_rate_ms;
static int g_rate_reset;
void dpl_render_osd(const char *text) { snprintf(g_osd_text, sizeof g_osd_text, "%s", text ? text : ""); }
void dpl_render_rate(float *fps, float *ms) { *fps = g_rate_fps; *ms = g_rate_ms; }
typedef struct { const dpl_text_item *it; unsigned n; int panel; const dpl_ui_item *ui; unsigned un; } menu_show_t;
static int ui_menu_items(const dpl_ui_item *it, unsigned n);   /* r392: after gxm/ui.inc; 0 = could not, use the text */
static void menu_show_rt(void *arg)          /* the last frame again, the menu over it, shown (render thread) */
{
    const menu_show_t *m = (const menu_show_t *)arg;
    if (g_own_last) { g_own_last = 0; xgl_shown_to(g_fbo_tex); }   /* gxm108: the frame's texture has no HUD and no light: the shown picture into it, once a menu */
    if (g_fbo_on) present_frame(g_last_pp);
    else {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        sc_off(); glViewport(0, 0, DISP_W, DISP_H);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f); glClear(GL_COLOR_BUFFER_BIT);
    }
    if (!m->ui || !ui_menu_items(m->ui, m->un)) txt_items(m->it, m->n, m->panel);
    xgl_swap_menu = 1;                        /* gxm86: the port's own menu is a menu frame */
    vglSwapBuffers(GL_FALSE);
    if (g_fbo_on) glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    gs_invalidate();
}
void dpl_render_menu_show_ui(const dpl_ui_item *ui, unsigned un, const dpl_text_item *items, unsigned n, int panel)
{
    g_rate_reset = 1;
    if (!g_on) { sceKernelDelayThread(16000); return; }
    menu_show_t m = { items, n, panel, ui, un };
    rq_call(menu_show_rt, &m);
}
/* the menu's frame (game thread, the game held in xd3d_r_present): paced by the display (vglSwapBuffers) */
void dpl_render_menu_show(const dpl_text_item *items, unsigned n, int panel)
{
    g_rate_reset = 1;
    if (!g_on) { sceKernelDelayThread(16000); return; }
    menu_show_t m = { items, n, panel };
    rq_call(menu_show_rt, &m);
}
/* The settings screen's movie player (vita/dpl_settings.c, before the game's image loads: no D3D yet): one frame of a
 * YUY2 picture (Y0 U Y1 V, w <= 640, h <= 480, BT.601 video range) fitted to the screen with black bars, the menu's
 * text over it, shown. Converted to RGBA on the render thread into one of three 640x480 textures in turn (the GPU may
 * still be drawing the frame before). */
#define PIC_W 640
#define PIC_H 480
typedef struct { const uint8_t *yuy2; int w, h, pitch; const dpl_text_item *it; unsigned n; } pic_show_t;
/* gxm13 (the user, 10-26): 1 = the picture stretched over the whole 960x544 screen, 0 = its aspect kept with black bars
 * (gxm12's); read every frame (the player's TRIANGLE toggles it) */
int dpl_render_picture_fit = 1;
static GLuint g_pic_tex[3], g_pic_prog;
static GLint g_pic_u = -1;
static float *g_pic_vb;
static unsigned g_pic_slot;
static int pic_init(void)
{
    if (g_pic_prog) return 1;
    static const char vs[] =
        "void main(float2 pos : POSITION, float2 uv : TEXCOORD0, out float4 opos : POSITION, out float2 ouv : TEXCOORD0)\n"
        "{ opos = float4(pos, 0.5, 1.0); ouv = uv; }\n";
    static const char fs[] =
        "float4 main(float2 uv : TEXCOORD0, uniform sampler2D tex) : COLOR { return float4(tex2D(tex, uv).rgb, 1.0); }\n";
    GLuint v = compile(GL_CG_VERTEX_SHADER_EXT, vs, "picture vs"), f = compile(GL_CG_FRAGMENT_SHADER_EXT, fs, "picture fs");
    g_pic_vb = (float *)gpu_alloc(3u * 16u * sizeof(float));
    if (!v || !f || !g_pic_vb) { RLOG("[fail] picture show: shaders or vertex memory\n"); return 0; }
    g_pic_prog = glCreateProgram();
    glAttachShader(g_pic_prog, v); glAttachShader(g_pic_prog, f);
    glBindAttribLocation(g_pic_prog, 0, "pos"); glBindAttribLocation(g_pic_prog, 1, "uv");
    glLinkProgram(g_pic_prog);
    g_pic_u = glGetUniformLocation(g_pic_prog, "tex");
    glGenTextures(3, g_pic_tex);
    for (int i = 0; i < 3; ++i) {
        glBindTexture(GL_TEXTURE_2D, g_pic_tex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, PIC_W, PIC_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    return 1;
}
static inline uint8_t pic_clamp(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
static void pic_begin(void)                  /* the display bound, black */
{
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    sc_off(); glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, DISP_W, DISP_H);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
}
static void pic_end(void)                    /* shown; the game's target bound again */
{
    vglSwapBuffers(GL_FALSE);
    if (g_fbo_on) glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    gs_invalidate();
}
static void pic_draw(const pic_show_t *m)    /* the picture, converted and drawn (dpl_render_picture_fit) */
{
    const int w = m->w > PIC_W ? PIC_W : m->w & ~1, h = m->h > PIC_H ? PIC_H : m->h;
    if (m->yuy2 && w > 0 && h > 0 && pic_init()) {
        const GLuint tex = g_pic_tex[g_pic_slot % 3u];
        glBindTexture(GL_TEXTURE_2D, tex);
        uint8_t *dst = (uint8_t *)vglGetTexDataPointer(GL_TEXTURE_2D);
        if (dst) {
            for (int y = 0; y < h; ++y) {                  /* BT.601 video range, 16.16 fixed point */
                const uint8_t *s = m->yuy2 + (size_t)y * (size_t)m->pitch;
                uint32_t *o = (uint32_t *)(dst + (size_t)y * PIC_W * 4u);
                for (int x = 0; x < w; x += 2, s += 4) {
                    const int u = s[1] - 128, v = s[3] - 128;
                    const int rv = 104597 * v, guv = -25675 * u - 53279 * v, bu = 132201 * u;
                    for (int k = 0; k < 2; ++k) {
                        const int yy = 76309 * (s[k * 2] - 16) + 32768;
                        o[x + k] = (uint32_t)pic_clamp((yy + rv) >> 16) | (uint32_t)pic_clamp((yy + guv) >> 16) << 8
                                 | (uint32_t)pic_clamp((yy + bu) >> 16) << 16 | 0xFF000000u;
                    }
                }
            }
            /* the whole screen (dpl_render_picture_fit), or fitted with the picture's aspect kept */
            int dw = DISP_W, dh = DISP_H;
            if (!dpl_render_picture_fit) { dh = DISP_W * h / w; if (dh > DISP_H) { dh = DISP_H; dw = DISP_H * w / h; } }
            const float u1 = (float)w / PIC_W, v1 = (float)h / PIC_H;
            float *q = g_pic_vb + (size_t)(g_pic_slot % 3u) * 16u;
            const float vtx[16] = { -1, -1, 0, v1,   1, -1, u1, v1,   -1, 1, 0, 0,   1, 1, u1, 0 };
            memcpy(q, vtx, sizeof vtx);
            g_pic_slot++;
            glViewport((DISP_W - dw) / 2, (DISP_H - dh) / 2, dw, dh);
            glUseProgram(g_pic_prog);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, tex);
            if (g_pic_u >= 0) glUniform1i(g_pic_u, 0);
            glBindBuffer(GL_ARRAY_BUFFER, g_vbo_attr[0]);
            vglBufferData(GL_ARRAY_BUFFER, q);
            glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (const void *)0);
            glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (const void *)8);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            glViewport(0, 0, DISP_W, DISP_H);
        }
    }
}
static void pic_show_rt(void *arg)
{
    const pic_show_t *m = (const pic_show_t *)arg;
    pic_begin();
    pic_draw(m);
    if (m->n) txt_items(m->it, m->n, 2);           /* each item on its own dark panel, readable over the picture */
    pic_end();
}
/* main thread, before the game runs (as dpl_render_menu_show): paced by the display */
void dpl_render_picture_show(const uint8_t *yuy2, int w, int h, int pitch, const dpl_text_item *items, unsigned n)
{
    if (!g_on) { sceKernelDelayThread(16000); return; }
    pic_show_t m = { yuy2, w, h, pitch, items, n };
    rq_call(pic_show_rt, &m);
}
#include "gxm/ui.inc"                      /* gxm14: the pre-boot screens' UI in the game's own font (dpl_render_ui_show) */
static int ui_menu_items(const dpl_ui_item *it, unsigned n)
{
    if (!g_ui_font_ok || !ui_init()) return 0;
    ui_items(it, n);
    return 1;
}
int dpl_render_get(int which)
{
    switch (which) {
    case DPL_RS_SETUP_RT: return g_setup_rt;
    case DPL_RS_DEFER_INPUTS: return g_defer_inputs;
    case DPL_RS_DEFER_TEX: return g_defer_tex;
    case DPL_RS_VSC_DELTA: return g_vsc_delta;
    case DPL_RS_ZCLIP: return g_zclip;
    case DPL_RS_VSFIX: return g_vsfix;
    case DPL_RS_PICTURE: return g_pic;
    case DPL_RS_GXD: return g_gxd;
    case DPL_RS_SCALE_GAME: return g_rs_game;
    case DPL_RS_SCALE_MENU: return g_rs_menu;
    case DPL_RS_DRAWN: return g_vw << 16 | g_vh;      /* the next frame's drawn size (read only) */
    case DPL_RS_FRAME: return g_rs_class;             /* read only */
    case DPL_RS_STATE: return g_rs_state;             /* read only */
    }
    return 0;
}
void dpl_render_set(int which, int v)        /* game thread, at the frame boundary: the ring drained first */
{
    if (which == DPL_RS_PICTURE) { picture_set(v); return; }   /* 0..2, and it drains the ring itself */
    if (which == DPL_RS_SCALE_GAME || which == DPL_RS_SCALE_MENU) {   /* no drain: the next frame's mapping takes it */
        int mx = which == DPL_RS_SCALE_GAME ? 5 : 3;
        v = v < 0 ? 0 : v > mx ? mx : v;
        if (which == DPL_RS_SCALE_GAME) g_rs_game = v; else g_rs_menu = v;
        RLOG("menu: render scale %s %d%%%s\n", which == DPL_RS_SCALE_GAME ? "in game" : "in menus", v < 5 ? k_rs_pct[v] : 0,
             v == 5 ? " (DYNAMIC)" : "");
        return;
    }
    rq_drain();
    v = v != 0;
    switch (which) {
    case DPL_RS_SETUP_RT: g_setup_rt = v; break;
    case DPL_RS_DEFER_INPUTS: g_defer_inputs = v; break;
    case DPL_RS_DEFER_TEX: g_defer_tex = v; break;
    case DPL_RS_VSC_DELTA: if (v && !g_vsc_delta) g_vsc_full = 1; g_vsc_delta = v; break;
    case DPL_RS_ZCLIP: g_zclip = v; break;
    case DPL_RS_VSFIX: g_vsfix = v; break;
    case DPL_RS_GXD: g_gxd = v; break;
    default: return;
    }
    static const char *const nm[] = { "draw setup on the render thread", "deferred vertex inputs", "deferred textures",
                                      "changed vertex constants only", "the game's depth clip planes (zclip)",
                                      "resident vertex programs (vsfix)", "-", "the direct GXM draw path (gxd)" };
    RLOG("menu: %s %s\n", nm[which], v ? "on" : "off");
}

static void exec_present(uint8_t *pl)
{
    const uint32_t *pp = (const uint32_t *)pl;
    vcd_present(pp[(16 + OSD_BYTES) / 4]);    /* gxm47: VERTEX CONSTANT DIGEST, cut on the recording side's stamp */
    memcpy(g_last_pp, pp, sizeof g_last_pp);
    if (pp[0] & 1u)                           /* gxm58: a census frame's present - the draws the render thread skipped in it */
        RLOG("census %s (gxm58): skipped on the render thread: program not ready %u, inputs not made %u, BOUNDS DROP %u, "
             "program not in the table %u\n", g_census_name, g_fs[0], g_fs[1], g_fs[2], g_fs[3]);
    memset(g_fs, 0, sizeof g_fs);
    tex_sweep();                              /* gxm95 */
    if (__builtin_expect(g_wet_drawn != 0u, 0)) { if (g_fbo_on && !g_own_done) wet_copy(pp); g_wet_n += g_wet_drawn; g_wet_drawn = g_wet_olds = 0u; }   /* gxm93: for the next frame's road */
    if (__builtin_expect(g_env_drawn != 0u, 0)) { if (g_fbo_on && !g_own_done) env_copy(pp); g_env_n += g_env_drawn; g_env_drawn = 0u; }   /* port (12-26): for the next frame's cars */
    g_view.ok = 0;                            /* gxm97: the next frame's camera */
    g_own_last = g_own_done; g_own_done = 0;  /* gxm108 */
    if (g_own_last) own_shown();              /* the frame, its light and its HUD are on the display */
    else if (g_fbo_on) present_frame(pp);     /* the game's frame onto the screen (the display is bound after) */
    else border_bars();
    if (pp[0] >> 1) shot_at_write((pp[0] >> 1) - 1u, pp);   /* gxm37 DPL_SHOT_AT: before the frame-rate line */
    static unsigned note_linger;
    char note[40];
    const unsigned built = __atomic_load_n(&g_sjob_built, __ATOMIC_ACQUIRE);   /* R483: before the head, so the difference is never below 0 */
    shader_note(__atomic_load_n(&g_sjob_head, __ATOMIC_ACQUIRE) - built, &note_linger, note, sizeof note);
    if (pl[16] || note[0]) {                  /* the frame-rate line (dpl_menu.c), a second row after a newline; R483: BUILDING SHADERS under them, or alone */
        char osd[OSD_BYTES + 1];
        memcpy(osd, pl + 16, OSD_BYTES);
        osd[OSD_BYTES] = 0;
        dpl_text_item it[3] = { { 10, 8, 2, DPL_TXT_YELLOW, "" }, { 10, 26, 2, DPL_TXT_YELLOW, "" } };
        char *nl = strchr(osd, '\n');
        if (nl) *nl = 0;
        snprintf(it[0].text, sizeof it[0].text, "%s", osd);
        if (nl) snprintf(it[1].text, sizeof it[1].text, "%s", nl + 1);
        unsigned rows = !osd[0] ? 0u : nl && it[1].text[0] ? 2u : 1u;
        if (note[0]) {                        /* from x 330: a plugin's own frame-rate box covers the corner (the user's: 0..318, 0..105) */
            it[rows] = (dpl_text_item){ 330, (int16_t)(8 + 18 * (int)rows), 2, DPL_TXT_YELLOW, "" };
            snprintf(it[rows].text, sizeof it[rows].text, "%s", note);
            rows++;
        }
        txt_items(it, rows, 2);
    }
    if (pp[0] & 1u) shot_full();              /* census=1 shot=1: this frame, as shown */
    screenshot();
    static uint64_t last_present;
    xgl_swap_menu = pp[(16 + OSD_BYTES) / 4 + 1] != 0u;   /* gxm86: this frame's class, stamped by xd3d_r_present (0 in game, 1 menu, 2 pause) */
    uint64_t s0 = sceKernelGetProcessTimeWide();
    vglSwapBuffers(GL_FALSE);
    uint64_t s1 = sceKernelGetProcessTimeWide();
    g_present_us += s1 - s0;
    __atomic_add_fetch(&g_rs_swap_us, (uint32_t)(s1 - s0), __ATOMIC_RELAXED);   /* for the DYNAMIC render scale */
    __atomic_add_fetch(&g_rs_swap_n, 1u, __ATOMIC_RELEASE);
    if (last_present) {
        const uint32_t gap = (uint32_t)(s1 - last_present);
        g_frame_us += gap;
        if (gap > g_frame_worst_us) g_frame_worst_us = gap;
        if (gap > 150000u) ++g_frames_over150;
        if (gap > 300000u) ++g_frames_over300;
    }
    last_present = s1;
    mg_vf_run();                              /* gxm/merge.inc (verify): the groups this frame sent, checked */
    if (g_fbo_on && xgl_fbo_force_ds && g_glr_idle < 1000u) {   /* gxm31: the game frame's depth kept while targets are drawn */
        xgl_fbo_force_ds(g_fbo, g_glr_idle < 2u);
        g_glr_idle++;
    }
    if (g_fbo_on) glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);   /* the next frame draws into the game's target */
    gs_invalidate();                          /* a new frame: send every state once */
    {   extern volatile int dpl_freeze_test __attribute__((weak)); extern void dpl_freeze_hold(int who) __attribute__((weak));   /* dpl_freeze.inc: FREEZE TEST */
        if (&dpl_freeze_test && __builtin_expect(dpl_freeze_test == 1, 0)) dpl_freeze_hold(1); }
    __atomic_add_fetch(&g_rq_frames_done, 1, __ATOMIC_RELEASE);
    if (g_rthread) sceKernelSignalSema(g_rq_frame, 1);
}
/* The frame boundary's game-thread work, split out of xd3d_r_present for the draw-pass offload (dpl_offload.c):
 * with the passes on the render thread the present runs there, and dpl_offload_handoff calls these on the
 * game thread instead. Off, xd3d_r_present calls them where they always were. */
static void present_game_head(void)
{
    {   const unsigned h = g_ck_push;                /* gxm58 census_k: the advance of the frame the game just closed */
        if (g_head_in_handoff) g_ck_pop = h;         /* gxm74: the hand-off waited for the region before: a frame it did not present is not owed any more */
        g_ck_adv[h % CK_RING] = dpl_fixdt_frames;
        __atomic_store_n(&g_ck_push, h + 1u, __ATOMIC_RELEASE); }
    if (g_hpre_pending) {                    /* r418: the last snapshot's hand-off never decided (a path dpl_offload.c misses) */
        RLOG("[fail] snapshot: %s got no hand-off decision; its HPRE says path 255\n", g_hpre_file);
        dpl_render_snapshot_hpre(dpl_offload_mode ? (uint32_t)dpl_offload_mode() : 0u, 0u, 255u,
                                 &dpl_offload_sort_region ? dpl_offload_sort_region : 0u);
    }
    if (__atomic_exchange_n(&g_snapshot_req, 0, __ATOMIC_ACQ_REL)) mem_snapshot();   /* the game thread, between frames */
    g_arena_serial0 = X_M32(0x3E50A0u);       /* for [fxstore]: the serial the next frame's records start from */
    {   extern uint32_t dpl_lightfill_frame __attribute__((weak));
        if (&dpl_lightfill_frame) dpl_lightfill_frame = g_frame + 1;    /* the frame the game builds next */
    }
}
static void present_game_side(void)
{
    poll_trigger();
    if (g_spool_every) {                      /* spool=1: the spool manager plans every frame (above) */
        static uint32_t told;
        uint32_t o = X_M32(0x339A38u);
        if (o) {
            if (o != told) { told = o; RLOG("spool manager at %08X: planning every frame (counter was %u)\n", o, X_M32(o + 0x176DCu)); }
            X_W32(o + 0x176DCu) = 0;
        }
    }
    if (g_lodbudget >= 0) {                   /* lodbudget=: the full-detail budget (above) */
        static int told = -1;
        if (told != g_lodbudget) { told = g_lodbudget; RLOG("full-detail budget 0x310F84: %u -> %d\n", X_M32(0x310F84u), g_lodbudget); }
        X_W32(0x310F84u) = (uint32_t)g_lodbudget;
    }
    for (unsigned i = 0; i < g_npoke; ++i)    /* poke=: held every frame (above) */
        if (g_poke[i][0] >= 0x10000u && g_poke[i][0] < 0x84000000u) X_W32(g_poke[i][0]) = g_poke[i][1];
    dpl_menu_frame();                         /* the options menu (dpl_menu.c): its settings, and the menu itself when opened */
    if (g_vplog > 0) {   /* rtrig vplog=N: the render views' view-projection for the next N frames (the standing-still
                          * view bug): view k = [0x39FC78 + 4k]; VP at view+0x120 (written by the lifted 0x260E0D, copied at
                          * 0x2611A3), its projection inputs at +0xF4 / +0x108 / +0x10C / +0x118 and +0x3FC */
        --g_vplog;
        for (uint32_t k = 0; k < 4; ++k) {
            uint32_t v = X_M32(0x39FC78u + 4u * k);
            if (v < 0x10000u) continue;
            float m[16], in[5];
            for (unsigned i = 0; i < 16; ++i) { uint32_t w = X_M32(v + 0x120u + 4u * i); memcpy(&m[i], &w, 4); }
            const uint32_t io[5] = { 0xF4u, 0x108u, 0x10Cu, 0x118u, 0x3FCu };
            for (unsigned i = 0; i < 5; ++i) { uint32_t w = X_M32(v + io[i]); memcpy(&in[i], &w, 4); }
            RLOG("[vplog] frame %u view %u @%08X: in %g %g %g %g | %g; VP %g %g %g %g / %g %g %g %g / %g %g %g %g / %g %g %g %g\n",
                 g_frame, k, v, (double)in[0], (double)in[1], (double)in[2], (double)in[3], (double)in[4],
                 (double)m[0], (double)m[1], (double)m[2], (double)m[3], (double)m[4], (double)m[5], (double)m[6], (double)m[7],
                 (double)m[8], (double)m[9], (double)m[10], (double)m[11], (double)m[12], (double)m[13], (double)m[14], (double)m[15]);
            /* decomp: the camera's world matrix as passed (+0x160), the view matrix built from it (+0xA0), fov (+0x3F8) */
            static const uint32_t blk[2] = { 0x160u, 0xA0u };
            static const char *const nm[2] = { "camera", "view" };
            for (unsigned b = 0; b < 2; ++b) {
                for (unsigned i = 0; i < 16; ++i) { uint32_t w = X_M32(v + blk[b] + 4u * i); memcpy(&m[i], &w, 4); }
                RLOG("[vplog]   view %u %s +%03X: %g %g %g %g / %g %g %g %g / %g %g %g %g / %g %g %g %g\n", k, nm[b], blk[b],
                     (double)m[0], (double)m[1], (double)m[2], (double)m[3], (double)m[4], (double)m[5], (double)m[6], (double)m[7],
                     (double)m[8], (double)m[9], (double)m[10], (double)m[11], (double)m[12], (double)m[13], (double)m[14], (double)m[15]);
            }
            { uint32_t w = X_M32(v + 0x3F8u); float fov; memcpy(&fov, &w, 4); RLOG("[vplog]   view %u fov +3F8 %g\n", k, (double)fov); }
        }
    }
    {   /* the effect store hook (decomp section 31): installed here, on the game thread, with dpl_fxhook on */
        extern dpl_effect_store_hook_fn dpl_effect_store_hook __attribute__((weak));
        if (&dpl_effect_store_hook) dpl_effect_store_hook = dpl_fxhook ? fx_store_hook : 0;
    }
    {   /* light-set probe (decomp's dangling-pointer theory): the effect parameters behind the garbage uploads point
         * into blocks of the game's 32-byte pool (0x1DE5B0; base [0x385E40], bitmap 0x385E84, a set bit = allocated).
         * Logged per frame when they change: the current effect pool [0x3F0EC4] (set by every effect constructor
         * 0x264660), and each watched block's allocated bit with its first 16 bytes */
        static const uint32_t watch[3] = { 0x38AC2Cu, 0x38AC4Cu, 0x38ACACu };
        static uint32_t last_pool = 1, last_bits = ~0u, logs;
        uint32_t pool = X_M32(0x3F0EC4u), base = X_M32(0x385E40u), bits = 0;
        if (base && base <= 0x38AC20u)
            for (unsigned k = 0; k < 3; ++k) {
                uint32_t i = (watch[k] - base) >> 5;
                bits |= ((X_M32(0x385E84u + 4u * (i >> 5)) >> (i & 31u)) & 1u) << k;
            }
        if ((pool != last_pool || bits != last_bits) && logs < 400) {
            ++logs;
            RLOG("[lsprobe] frame %u: effect pool [3F0EC4] %08X%s; 32-byte base %08X, blocks 9/10/13 allocated %u%u%u%s\n",
                 g_frame, pool, pool != last_pool ? " (changed)" : "", base, bits & 1u, (bits >> 1) & 1u, (bits >> 2) & 1u,
                 bits != last_bits ? " (changed)" : "");
            for (unsigned k = 0; k < 3; ++k) {
                uint32_t a = watch[k];        /* block starts (the base ends in 0x0C, so they are not 32-aligned) */
                RLOG("[lsprobe]   block %08X: %08X %08X %08X %08X  %08X %08X %08X %08X\n", a, X_M32(a), X_M32(a + 4u),
                     X_M32(a + 8u), X_M32(a + 12u), X_M32(a + 16u), X_M32(a + 20u), X_M32(a + 24u), X_M32(a + 28u));
            }
            last_pool = pool; last_bits = bits;
        }
    }
    if (g_occl >= 0) {                        /* occl=: the room/occluder culling switch (above) */
        static int told = -1;
        if (told != g_occl) { told = g_occl; RLOG("occlusion culling byte 0x312938: %u -> %d\n", X_M8(0x312938u), g_occl); }
        X_W8(0x312938u) = (uint8_t)g_occl;
    }
}
void dpl_present_game_side(void)            /* dpl_offload_handoff: a snapshot here gets its HPRE from the hand-off (r418) */
{
    g_head_in_handoff = 1; present_game_head(); g_head_in_handoff = 0;
    g_wx_hand = 1; present_game_side(); g_wx_hand = 0;   /* gxm100: a look at the wheels here is one frame newer than the picture */
}

/* The render scale (above): the next frame's drawn size, and the scissor's bounds on the render thread in order */
static void exec_vis(uint8_t *pl)
{
    const int32_t *v = (const int32_t *)pl;
    if (g_rt_cur) { g_rt_sv_rvw = v[0]; g_rt_sv_rvh = v[1]; return; }   /* gxm31: the game frame's, while a target is bound */
    g_rvw = v[0]; g_rvh = v[1];
}
static void vis_set(int w, int h)
{
    if (w == g_vw && h == g_vh) return;
    static unsigned logs;
    if (logs < 64) { logs++; RLOG("render scale: %dx%d from %dx%d (frame %u)\n", w, h, g_vw, g_vh, g_frame); }
    g_vw = w; g_vh = h;
    int32_t *v = (int32_t *)rq_begin(8);
    v[0] = w; v[1] = h;
    rq_commit(exec_vis);
}
/* The percentage for the next frame: in game (a letterboxed frame) or a menu. DYNAMIC, every 15 frames: the swap's
 * average wait over 2 ms (the display queue full, the GPU behind) is a step down; under 0.5 ms for `need` windows a
 * step up, and a step up undone at once doubles `need` (up to 32 windows) so it does not swing; one that holds
 * halves it again. */
static int rs_pct(int ingame)
{
    if (!ingame) return k_rs_pct[g_rs_menu & 3];
    if (g_rs_game < 5) return k_rs_pct[g_rs_game];
    static unsigned nf, low, need = 4, since_up = 99;
    if (++nf >= 15) {
        uint32_t us = __atomic_exchange_n(&g_rs_swap_us, 0u, __ATOMIC_ACQ_REL);
        unsigned n = __atomic_exchange_n(&g_rs_swap_n, 0u, __ATOMIC_ACQ_REL);
        unsigned avg = n ? us / n : 0;
        nf = 0;
        if (since_up < 99) since_up++;
        if (since_up == 3 && need > 4) need /= 2;
        if (avg > 2000) {
            if (g_rs_dyn < 4) { g_rs_dyn++; g_rs_steps[0]++; if (since_up <= 2 && need < 32) need *= 2; }
            low = 0;
        } else if (avg < 500) {
            if (++low >= need && g_rs_dyn > 0) { g_rs_dyn--; g_rs_steps[1]++; low = 0; since_up = 0; }
        } else low = 0;
    }
    return k_rs_pct[g_rs_dyn];
}

void xd3d_r_present(unsigned frame, unsigned draws)
{
    if (!g_on) return;
    glr_leave();                                  /* gxm31: the records back to the game frame */
    if (g_own_st == 1) own_emit();                /* gxm108: no HUD this frame */
    else if (__builtin_expect(dpl_pic_live, 0) && !g_own_st && own_want()) { memset(&g_own, 0, sizeof g_own); own_emit(); }   /* port (12-26): a frame without the game's chain: the light's curve all the same */
    g_own_st = 0;
    const int rt = rt_direct();              /* the render thread running the moved passes (dpl_offload.c) */
    const int rg = !rt && dpl_render_rg_busy && rg_thread();   /* the passes' own thread (mode 3): the hand-off did the game side */
    if (!rt && !rg) present_game_head();
    uint64_t pt0 = sceKernelGetProcessTimeWide();
    {   /* the present: census shot flag, and (DPL_FBO) this frame's letterbox band for the crop; then the
         * frame-rate line (dpl_menu.c, "" none) */
        uint32_t *pp = (uint32_t *)rq_begin(16 + OSD_BYTES + 8);   /* gxm47: + the [vcdig] stamp; gxm86: + this frame's class */
        pp[0] = (g_census_on && g_shot_req ? 1u : 0u) | shot_at_due(frame) << 1;   /* gxm37: bits 1..31 = DPL_SHOT_AT's present + 1 */
        pp[1] = g_fbo_on && !g_native && g_crop && g_lb_h > 0;   /* native: the band was mapped to the screen already */
        pp[2] = (uint32_t)g_lb_y; pp[3] = (uint32_t)g_lb_h;
        if (g_fbo_on && g_native && (g_vw < g_tw || g_vh < g_th_rec)) { pp[1] = 2; pp[2] = (uint32_t)g_vw; pp[3] = (uint32_t)g_vh; }   /* the render scale */
        memcpy(pp + 4, g_osd_text, OSD_BYTES);
        pp[(16 + OSD_BYTES) / 4] = frame;           /* gxm47 N14 D3: the [vcdig] stamp, the guest's Present number (GPU_HALF_SPEC 6b) */
        pp[(16 + OSD_BYTES) / 4 + 1] = (uint32_t)g_rs_class;   /* gxm86: THIS frame's class: set at the last present (below, after this record),
                                                * the word dpl_offload.c read at this frame's start (dpl_render_get(DPL_RS_FRAME)) */
    }
    {   /* the frame rate over the last second, for the menu and the line (a menu's pause starts it again) */
        static uint64_t t0; static unsigned nf;
        uint64_t now = sceKernelGetProcessTimeWide();
        if (g_rate_reset || !t0) { g_rate_reset = 0; t0 = now; nf = 0; }
        else if (++nf, now - t0 >= 1000000) { g_rate_fps = (float)nf * 1e6f / (float)(now - t0); g_rate_ms = (float)(now - t0) / 1000.0f / (float)nf; t0 = now; nf = 0; }
    }
    rq_commit(exec_present);
    {   /* the city's model lookups this frame (dpl_lod_hle.c): which containers, and why refused */
        extern void dpl_lookups_frame(char *out, unsigned cap) __attribute__((weak));
        if (dpl_lookups_frame) {
            static char lk[4096];
            dpl_lookups_frame(g_census_on ? lk : NULL, sizeof lk);
            if (g_census_on) cz("model lookups this frame:%s\n", lk);
        }
    }
    if (g_census_on) census_finish(frame);
    {   /* the model lookups are tallied only through a census frame (dpl_lod_hle.c: a search per lookup) */
        extern int dpl_lookup_tally __attribute__((weak));
        if (&dpl_lookup_tally) dpl_lookup_tally = 0;   /* on again by a census's start (below) */
    }
    for (unsigned k = 0; k < 4; ++k) { g_vsl_p[k] += g_vsl_f[k]; g_vsl_f[k] = 0; }
    g_rq_frames_sub++;
    if (g_rthread && !rt) {                        /* at most one frame in flight: wait for the one before this */
        g_rq_pending = 0;
        sceKernelSignalSema(g_rq_wake, 1);
        uint64_t w0 = sceKernelGetProcessTimeWide();
        while (g_rq_frames_sub - __atomic_load_n(&g_rq_frames_done, __ATOMIC_ACQUIRE) > 1) {
            SceUInt timeout = 100000;
            sceKernelWaitSema(g_rq_frame, 1, &timeout);
        }
        const uint64_t wd = sceKernelGetProcessTimeWide() - w0;
        g_rt_frame_wait_us += wd;
        __atomic_store_n(&dpl_render_frame_wait_cum_us, __atomic_load_n(&dpl_render_frame_wait_cum_us, __ATOMIC_RELAXED) + wd,
                         __ATOMIC_RELAXED);   /* gxm34 */
    }
    g_frame = frame;
    g_draw_index = 0;
    uint64_t pt1 = sceKernelGetProcessTimeWide();
    gpu_free_due();
    g_pt_free += sceKernelGetProcessTimeWide() - pt1;
    {   /* the next frame's mapping: the letterbox band to the whole screen, or the plain one */
        static int was;
        int crop = g_crop && g_lb_h > 0;
        /* The in-game menus take the menu scale over the letterboxed scene. START is input action 8 of the in-race
         * update's 0xA5050 (0xA5154..0xA5192): it opens the in-game menu controller C = S + 0x30 (S = the in-race state
         * [0x339B54]) through 0xA12B0 ("MAIN" / "TRMAIN") and sets C + 0x1C = [S + 0x4C] = 1, cleared by 0x9FDA0 on
         * close (confirmed on the device with r182's readout: GAME P00000 driving, PAUSE P0111x paused). Action 0x10
         * opens another screen (probably the map), the only writer of [0x328854]. The world-frozen byte [0x328856] is
         * not used: the script's pause control (0xA5400, 0xA4FA0, 0xA58D0) sets it too. */
        uint8_t paused = X_M8(0x328854u);
        {   uint32_t s = X_M32(0x339B54u);
            if (s >= 0x10000u && s < 0x84000000u && X_M8(s + 0x4Cu)) paused = 1;
        }
        {   static int was_p = -1; static unsigned logs;
            if (paused != was_p && logs < 200) { logs++; RLOG("in-game menu %s (frame %u)\n", paused ? "open" : "closed", g_frame); }
            was_p = paused;
        }
        /* r188: the front end draws its 3D backdrop letterboxed too (the user: "the main menu thinks it's in the game"),
         * so in game also needs the in-race manager's state, the low byte of [[[0x339B4C] + 0xB4] + 8] (the
         * coordinator's RE: 0x93 while racing; 93 on the device's r182 readout driving and paused). r189: the main menu
         * reads S-- (the chain is not there: no in-race manager), so not readable counts as a menu too. */
        {   uint32_t mg = X_M32(0x339B4Cu), cs = mg >= 0x10000u && mg < 0x84000000u ? X_M32(mg + 0xB4u) : 0u;
            int sid = cs >= 0x10000u && cs < 0x84000000u ? (int)X_M8(cs + 8u) : -1;
            static int was_sid = -2; static unsigned logs;
            if (sid != was_sid && logs < 200) { logs++; RLOG("game state %02X (frame %u, letterboxed %d)\n", sid & 0xFF, g_frame, g_lb_h > 0); }
            was_sid = sid; g_rs_state = sid;
        }
        /* r332 (the user 10-27: GAME WIDESCREEN on cost ~10 fps): the game draws no letterbox bars in 16:9, so every game
         * frame classed as a menu - DRAW PASSES IN MENUS kept the passes on core 0 (+~20 ms a frame) and the menu render
         * scale applied. In 16:9 the in-race state alone decides (the front end still reads S--, or another state). */
        static int ws = -1;
        if (ws < 0) { const char *e = getenv("DPL_WIDESCREEN"); ws = !(e && atoi(e) == 0); }
        g_rs_class = paused ? 2 : (g_lb_h > 0 || ws) && g_rs_state == 0x93 ? 0 : 1;   /* for the frame-rate line: GAME / MENU / PAUSE */
        static int was_;
        const int wl = g_rs_class == 0 || (g_rs_class == 2 && was_);   /* gxm97: the race state only (not the garage, a menu or a cutscene); a pause out of it keeps it, and shows every choice made in it (BA486) */
        was_ = wl;
        dpl_rain_live = wl ? dpl_rain : 0;
        dpl_pic_live = wl ? (dpl_movie_light != 0) | (dpl_saturation != 2) << 1 | (dpl_night_light != 2) << 2 : 0; dpl_movie_live = dpl_pic_live & 1;   /* port (12-26) */
        g_rain_seen = g_rain_done = 0;
        if (__builtin_expect(dpl_rain_live, 0)) wheel_sample(g_rs_class == 2);   /* gxm100 */
        if (dpl_rain_live | dpl_movie_live) g_rain_scroll = (float)(sceKernelGetProcessTimeWide() / 1000u % 200000u) / 200000.0f;   /* the clouds: one picture in 200 s */
        dpl_draw_mat_on = dpl_rain_live | dpl_movie_live ? 2 : dpl_road_refl != 0;    /* gxm93: DrawRun hands the materials over from the next run on; gxm97: 2 in every routine */
        if (g_fbo_on && g_native) {           /* native: into the top-left W x H of the target (the render scale) */
            int pct = rs_pct(g_rs_class == 0);
            int w = (DISP_W * pct + 50) / 100, h = (DISP_H * pct + 50) / 100;
            vis_set(w, h);
            g_sx = (float)w / 640.0f;
            if (crop) { g_sy = (float)h / (float)g_lb_h; g_ox = 0; g_oy = -(int)lroundf((float)g_lb_y * g_sy); }   /* the band onto all of it */
            else { g_sy = (float)h / 480.0f; g_ox = g_oy = 0; }
        }
        else if (g_fbo_on) { /* the game's frame keeps its 1:1 mapping; the crop is the present's (above) */ }
        else if (crop) {                      /* native, or no target: the band onto the whole of the 960x544 */ g_sx = (float)DISP_W / 640.0f; g_sy = (float)DISP_H / (float)g_lb_h; g_ox = 0; g_oy = -(int)lroundf((float)g_lb_y * g_sy); }
        else { g_sx = g_sx0; g_sy = g_sy0; g_ox = g_ox0; g_oy = g_oy0; }
        if (crop != was) { was = crop; RLOG("letterbox %s (viewport y %d, %d lines)\n", crop ? "cropped to the screen" : "off", g_lb_y, g_lb_h); }
        g_lb_y = g_lb_h = 0;
    }
    uint64_t pt2 = sceKernelGetProcessTimeWide();
    if (!rt && !rg) present_game_side();             /* the game thread's part of the frame boundary (below) */
    int census_req = __atomic_exchange_n(&g_census_req, 0, __ATOMIC_ACQ_REL);   /* gxm38: 1 rtrig.txt, 2 the pad */
    uint32_t ck_adv = ~0u;
    {   /* gxm58 census_k: THIS present's frame's advance (the game side pushed it: in order, one a frame), against the next K */
        const unsigned h = __atomic_load_n(&g_ck_push, __ATOMIC_ACQUIRE);
        if (!rt && !rg) g_ck_pop = h - 1u;           /* gxm74: the game thread presents the frame it closed last (a menu frame's hand-off closed it too: two in, one out) */
        if (h - g_ck_pop > CK_RING) { if (g_ck_bad++ < 4) RLOG("[fail] census_k: %u frames closed, not presented (> %u): resynchronised\n", h - g_ck_pop, CK_RING); g_ck_pop = h - 1u; }
        if (h != g_ck_pop) ck_adv = g_ck_adv[g_ck_pop++ % CK_RING];
        else if (__atomic_load_n(&g_ck_n, __ATOMIC_ACQUIRE) && g_ck_bad++ < 4) RLOG("[fail] census_k: a present with no closed frame (frame %u)\n", frame);
        if (g_ck_i < g_ck_n && dpl_fixdt_hz && ck_adv != ~0u) {
            if (ck_adv == g_ck[g_ck_i]) { if (!census_req) census_req = 3; else RLOG("[fail] census_k: advance %u met another census request\n", ck_adv); g_ck_i++; }
            else if (ck_adv > g_ck[g_ck_i]) { RLOG("[fail] census_k: advance %u passed (this frame's is %u): not taken\n", g_ck[g_ck_i], ck_adv); g_ck_i++; }
        }
    }
    int census_go = census_req != 0;
    if (census_req == 3) {                    /* gxm58 census_k<K>: the frame after advance K, with its picture */
        __atomic_store_n(&g_shot_req, 1, __ATOMIC_RELAXED);
        census_go = ux0_room((uint64_t)CBUF_CAP + 54u + 3ull * DISP_W * DISP_H, "census", "census_*.txt / .bmp");
        if (census_go) {
            snprintf(g_census_name, sizeof g_census_name, "census_k%u", ck_adv);
            RLOG("census requested (census_k, gxm58): advance %u, frame %u -> %s.txt + .bmp\n", ck_adv, frame + 1, g_census_name);
        }
    }
    if (census_req == 2) {                    /* gxm38: census_<k>, never over an older one, and room on ux0 for it */
        const int shot = __atomic_load_n(&g_shot_req, __ATOMIC_RELAXED);
        census_go = ux0_room((uint64_t)CBUF_CAP + (shot ? 54u + 3ull * DISP_W * DISP_H : 0u), "census", "census_*.txt / .bmp");
        if (census_go) {
            static unsigned k;
            char p[64];
            SceIoStat st;
            do { snprintf(g_census_name, sizeof g_census_name, "census_%u", ++k); snprintf(p, sizeof p, "ux0:data/DPLVita/%s.txt", g_census_name); }
            while (sceIoGetstat(p, &st) >= 0);
            RLOG("census requested (the pad): frame %u -> %s.txt%s\n", frame + 1, g_census_name, shot ? " + .bmp" : "");
        }
    } else if (census_req == 1) snprintf(g_census_name, sizeof g_census_name, "census");
    if (census_go) {                          /* census=1: the frame starting now */
        if (!g_cbuf) g_cbuf = (char *)malloc(CBUF_CAP);
        if (g_cbuf) {
            g_cbuf_n = 0; g_census_n = 0; g_census_on = 1;
            { extern int dpl_lookup_tally __attribute__((weak)); if (&dpl_lookup_tally) dpl_lookup_tally = 1; }
            cz("census of frame %u (after %u); skipvs", frame + 1, frame);
            for (unsigned k = 0; k < g_nskipvs; ++k) cz(" %08X", g_skipvs[k]);
            cz("\n");
            /* gxm41: the game frame's mapping as the records see it (guest pixel -> game-frame target): GLR_BB scales the
             * back buffer's texel coordinates by its 640x480 size over the whole game-frame texture */
            cz("game frame: target %dx%d (rec height %d), scale %.4f x %.4f, offset %d,%d, drawn %dx%d; picture %d (native %d, crop %d, "
               "letterbox y %d h %d); fbo %d; SPEED BLUR + GLOW %d, %u targets\n", g_tw, g_th, g_th_rec, (double)g_sx, (double)g_sy,
               g_ox, g_oy, g_vw, g_vh, g_pic, g_native, g_crop, g_lb_y, g_lb_h, g_fbo_on, dpl_glow_real, g_glr_n);
            /* the model containers (the static manager 0x39FC34, table at +0x184; tools/match names): a city
             * model is drawn only while its container is there with the loaded byte (+0x10) set (0x24F7B0) */
            /* a model handle is container << 16 | model (0x24F7B0); the prototype's debug menu took containers
             * up to 65536, so the table runs past the first 64 - 1024 here, with each one's first words */
            unsigned bad = 0;
            for (unsigned k = 0; k < 1024 && bad < 8; ++k) {
                uint32_t mc = X_M32(0x39FDB8u + 4u * k);
                if (!mc) continue;
                if (mc < 0x80000000u || mc >= 0x84000000u) { cz("container %4u %08X (not in RAM)\n", k, mc); bad++; continue; }
                uint32_t info = X_M32(mc + 0x1Cu);
                cz("container %4u %08X loaded %u models %4u | %08X %08X %08X %08X %08X %08X %08X %08X\n", k, mc, X_M8(mc + 0x10u),
                   info >= 0x80000000u && info < 0x84000000u ? X_M32(info + 8u) : 0u,
                   X_M32(mc), X_M32(mc + 4u), X_M32(mc + 8u), X_M32(mc + 12u), X_M32(mc + 16u), X_M32(mc + 20u), X_M32(mc + 24u), X_M32(mc + 28u));
            }
            {   /* the spool manager's plan state ([0x339A38]): counter, last plan result, overstretched flag */
                uint32_t sm = X_M32(0x339A38u);
                if (sm) { char sp[1600]; spool_state(sp, sizeof sp); cz("streamer: %s\n", sp); }
                { static char gs[6000]; grid_state(gs, sizeof gs, 1); cz("grid: %s\n", gs); }
            }
            /* the decomp session's leads: the dword 0x3E0048 (nonzero: the model paths 0x25E670 / 0x25EEC0 return
             * at once and 0x25F630 swaps every instance's shader), and the renderer's LOD tweakables ("Choose Lod",
             * "min hyperlow screen width/height", ...): {name[0x200], a, b, value} from 0x3E50D0, set up in 0x24D960 */
            {   /* the full-detail budget counter (lodbudget= above), at the start of the frame */
                uint32_t a = X_M32(0x339C10u), b = a ? X_M32(a + 8u) : 0;
                cz("full-detail counter at start %u (budget [0x310F84] %u); [0x39A410] %08X, projection scale [0x39A41C] %g\n",
                   b ? X_M32(b + 0x7BCu) : 0xFFFFFFFFu, X_M32(0x310F84u), X_M32(0x39A410u), (double)(*(const float *)X_G(0x39A41Cu)));
            }
            {   /* the LOD choice's camera (0x231E00 measures distances from [0x39BEC0..C8]) against the camera the
                 * frame is drawn with (s_CamPos, D3D vertex constant c-12, hardware slot 84) */
                const float *rc = xd3d_state.vsc[84];
#if DPL_N14
                if (xd3d_vsc_tok(84u))                   /* gxm47 N14 (not a W slot; guarded anyway) */
                    cz("LOD camera %g %g %g | drawn camera (c-12) token\n", (double)(*(const float *)X_G(0x39BEC0u)),
                       (double)(*(const float *)X_G(0x39BEC4u)), (double)(*(const float *)X_G(0x39BEC8u)));
                else
#endif
                cz("LOD camera %g %g %g | drawn camera (c-12) %g %g %g\n", (double)(*(const float *)X_G(0x39BEC0u)),
                   (double)(*(const float *)X_G(0x39BEC4u)), (double)(*(const float *)X_G(0x39BEC8u)), (double)rc[0], (double)rc[1], (double)rc[2]);
            }
            {   /* the draw-time shader resolution 0x24AADB (from 0x265400): its manager [0x3E387C] and mode word
                 * +0x9D8 (2: materials mapped through the table at 0x3E0128) - queued records are identical in a
                 * paused (flat) and a textured frame, so the switch happens here or later */
                uint32_t m = X_M32(0x3E387Cu);
                cz("shader manager [0x3E387C] %08X mode +0x9D8 %08X; table 0x3E0128: %08X %08X %08X %08X\n", m,
                   m >= 0x80000000u && m < 0x84000000u ? X_M32(m + 0x9D8u) : 0xFFFFFFFFu,
                   X_M32(0x3E0128u), X_M32(0x3E012Cu), X_M32(0x3E0130u), X_M32(0x3E0134u));
            }
            cz("flag 0x3E0048 = %08X; hyperlow min screen w %g h %g (0x3E52D8 / 0x3E54E4)\n", X_M32(0x3E0048u),
               (double)(*(const float *)X_G(0x3E52D8u)), (double)(*(const float *)X_G(0x3E54E4u)));
            for (unsigned k = 0; k < 96; ++k) {
                uint32_t d = 0x3E50D0u + k * 0x20Cu;
                char nm[48]; unsigned i;
                for (i = 0; i + 1 < sizeof nm; ++i) { uint8_t ch = X_M8(d + i); if (!ch) break; if (ch < 0x20 || ch > 0x7E) { i = 0; break; } nm[i] = (char)ch; }
                nm[i] = 0;
                if (i < 3) break;
                uint32_t v = X_M32(d + 0x208u);
                cz("tweak %2u %-40s %08X (%g) a %08X b %08X\n", k, nm, v, (double)(*(const float *)X_G(d + 0x208u)), X_M32(d + 0x200u), X_M32(d + 0x204u));
            }
        } else RLOG("census: no memory\n");
    }
    xv_fail_report();                         /* xk_failwatch.c: the 30 s summary of silent failures */
    g_pt_misc += sceKernelGetProcessTimeWide() - pt2;
    if (!g_stats_t0) g_stats_t0 = sceKernelGetProcessTimeWide();
    uint64_t now = sceKernelGetProcessTimeWide();
    static unsigned frames;
    frames++;
    if (now - g_stats_t0 >= 5000000) {
        double s = (now - g_stats_t0) / 1e6;
        RLOG("%.1f fps, %u draws (%u skipped), %u triangles a frame; %.2f ms a frame in draw calls; frame %u (%u draws); "
             "textures: %u re-copied, %u KB copied; vertex cache %u made (%u KB), ring %u KB this frame\n",
             frames / s, g_stats_draws / (frames ? frames : 1), g_stats_skipped / (frames ? frames : 1),
             g_stats_tris / (frames ? frames : 1), g_stats_us / 1000.0 / (frames ? frames : 1), frame, draws,
             g_tex_recopies, g_tex_copied_kb, g_vc_made, g_vc_kb, g_repack_used >> 10);
        tex_table_report();                               /* gxm95 */
        {   unsigned mf[4]; xgl_menu_fps_take(mf);   /* gxm86 MENU FRAME RATE */
            if (mf[1] || mf[2] || mf[3] || dpl_menu_fps != 60)
                RLOG("  MENU FRAME RATE %d (gxm86): shown in 5 s: game %u, menu at 60 %u, menu at 30 %u (2-vblank waits done %u)\n",
                     dpl_menu_fps, mf[0], mf[1], mf[2], mf[3]);
        }
        if (g_sjob_queued || g_tex_repaired) {   /* ASYNC SHADER COMPILES / the descriptor repair (exec_tex), totals */
            RLOG("  shaders in the background: %u queued, %u built, %u failed, %u in the thread now, %u draw lookups skipped waiting; "
                 "texture descriptors set up again %u\n", g_sjob_queued, g_sjob_done, g_sjob_failed,
                 g_sjob_head - __atomic_load_n(&g_sjob_tail, __ATOMIC_ACQUIRE), g_sjob_waits, g_tex_repaired);
        }
        if (g_memlog) {   /* rtrig.txt mem=1. (With vitaGL, vglMemFree walked the heap, 0.6-0.7 s: a hitch each time, so it left the
                           * 5 s lines. The own GXM layer's only reads a counter: gxm/xgl_core.c.) */
            g_memlog = 0;
            uint64_t m0 = sceKernelGetProcessTimeWide();
            vgl_lock();
            unsigned ram = (unsigned)(vglMemFree(VGL_MEM_RAM) >> 10), vram = (unsigned)(vglMemFree(VGL_MEM_VRAM) >> 10);
            vgl_unlock();
            RLOG("GPU layer free: RAM %u KB, CDRAM %u KB (%.1f ms to count)\n", ram, vram, (sceKernelGetProcessTimeWide() - m0) / 1000.0);
        }
        {   /* a frame's time: in draw calls (by stage), in the swap, and the rest - the game's own code and
             * the HLE around it, on the same core */
            double fr = frames ? (double)frames : 1.0, ms = 1000.0 * fr;
            double drawn = (double)(g_tp[0] + g_tp[1] + g_tp[2] + g_tp[3] + g_tp[4] + g_tp[5]);
            if (dpl_gxm_prof)
                RLOG("frame %.1f ms = draws %.1f (setup %.1f attrs %.1f tex %.1f state %.1f uniforms %.1f gl %.1f) + swap %.1f + game %.1f\n",
                     g_frame_us / ms, drawn / ms, g_tp[0] / ms, g_tp[1] / ms, g_tp[2] / ms, g_tp[3] / ms, g_tp[4] / ms, g_tp[5] / ms,
                     g_present_us / ms, ((double)g_frame_us - drawn - (double)g_present_us) / ms);
            else
                RLOG("frame %.1f ms + swap %.1f (RENDER THREAD PROFILER off; turn it on for the draws' split)\n", g_frame_us / ms, g_present_us / ms);   /* gxm45: wording */
            RLOG("  worst frame %.1f ms; over 150 ms: %u, over 300 ms: %u (of %.0f frames)\n", g_frame_worst_us / 1000.0, g_frames_over150, g_frames_over300, fr);
            char gt[224] = "";                 /* gxm28 GPU TIME (gxm/xgl_core.c): the GPU's own time a frame, fragment side */
            {   extern void xgl_gputime_take(double *, unsigned *, double *, unsigned *, double *, unsigned *, unsigned *, double *) __attribute__((weak));
                extern int xgl_gputime_on(void) __attribute__((weak));
                if (xgl_gputime_take) {
                    double g_ms, d_ms, m_ms, o_ms; unsigned sc, dsc, skip, waits;
                    xgl_gputime_take(&g_ms, &sc, &d_ms, &dsc, &m_ms, &skip, &waits, &o_ms);
                    if (xgl_gputime_on && xgl_gputime_on())
                        snprintf(gt, sizeof gt, "; GPU %.1f ms a frame (display scenes %.1f, %.1f scenes a frame, longest %.1f ms%s; "
                                 "timer %.1f waits, %.3f ms a frame)", g_ms / fr, d_ms / fr, sc / fr, m_ms, skip ? ", some not timed" : "",
                                 waits / fr, o_ms / fr);
                    else snprintf(gt, sizeof gt, "; GPU TIME off");
                }
            }
            RLOG("  present %.1f ms (gpu_free_due %.1f, trigger+fail %.1f)%s; vertex streams hashed %.0f KB in %.1f ms (%.0f calls, %.0f MB/s, "
                 "prefetch %s), sampled %.0f times in %.2f ms (1 in 8 timed), converted in %.1f ms\n",
                 g_pt_total / ms, g_pt_free / ms, g_pt_misc / ms, gt, (double)g_vh_bytes / 1024.0 / fr, g_vh_us / ms, g_vh_n / fr,
                 g_vh_us ? (double)g_vh_bytes / (double)g_vh_us : 0.0, dpl_vc_hash_pf ? "on" : "off", g_vs_n / fr, g_vs_us / ms, g_rp_us / ms);
            if (g_rthread) {
                extern int dpl_cores_role_core(int role) __attribute__((weak));
                RLOG("  render thread (core %d): busy %.1f ms, idle %.1f ms a frame; the game's thread waited %.1f ms a frame for it\n",
                     dpl_cores_role_core ? dpl_cores_role_core(1) : -1, g_rt_busy_us / ms, g_rt_wait_us / ms, g_rt_frame_wait_us / ms);
            }
            if (g_fbo_on && g_native) {           /* the render scale (above) */
                RLOG("  render scale: drawn at %dx%d now; in game %s, menus %d%%; dynamic level %d%% (steps down %u, up %u)\n",
                     g_vw, g_vh, g_rs_game < 5 ? (const char *[]){ "100%", "90%", "75%", "67%", "50%" }[g_rs_game] : "DYNAMIC",
                     k_rs_pct[g_rs_menu], k_rs_pct[g_rs_dyn], g_rs_steps[0], g_rs_steps[1]);
            }
            {   extern void dpl_offload_report(double fr) __attribute__((weak));   /* the draw passes on core 2 (dpl_offload.c) */
                if (dpl_offload_report) dpl_offload_report(fr); }
            {   extern void dpl_cores_report(double frames) __attribute__((weak));   /* each core's and thread's load (dpl_cores.c) */
                if (dpl_cores_report) dpl_cores_report(fr); }
            gxd_report(fr);                       /* the direct GXM draw path (dpl_gxd.inc) */
            {   /* the effect spawns since the last line (the coordinator's ring, dpl_lod_fx_hle.c): each id with its spawn
                 * site and count - a burnout shows which ids are the car smoke (CAR SMOKE's list) */
                extern uint32_t dpl_fx_spawn_ring[] __attribute__((weak)), dpl_fx_spawn_pos __attribute__((weak)),
                                dpl_fx_blocked __attribute__((weak));
                static uint32_t seen;
                if (&dpl_fx_spawn_pos && dpl_fx_spawn_ring) {
                    uint32_t pos = dpl_fx_spawn_pos, from = pos - seen > 64u ? pos - 64u : seen;
                    struct { uint32_t id, ret; unsigned n; } u[24]; unsigned nu = 0;
                    for (uint32_t i = from; i < pos; ++i) {
                        uint32_t id = dpl_fx_spawn_ring[2u * (i & 63u)], ret = dpl_fx_spawn_ring[2u * (i & 63u) + 1u];
                        unsigned k = 0;
                        while (k < nu && (u[k].id != id || u[k].ret != ret)) ++k;
                        if (k == nu && nu < 24) { u[nu].id = id; u[nu].ret = ret; u[nu].n = 0; nu++; }
                        if (k < nu) u[k].n++;
                    }
                    if (nu) {
                        char b[24 * 26 + 1]; unsigned o = 0;
                        for (unsigned k = 0; k < nu; ++k) o += (unsigned)snprintf(b + o, sizeof b - o, " %08X@%06X x%u", u[k].id, u[k].ret, u[k].n);
                        RLOG("  effect spawns (5 s, %u, %u blocked so far):%s\n", pos - seen, &dpl_fx_blocked ? dpl_fx_blocked : 0u, b);
                    }
                    seen = pos;
                }
            }
            {   /* the game's disc reads in these 5 s (xk_file.c): the city's streaming */
                extern void xk_file_read_stats(char *out, unsigned cap) __attribute__((weak));
                if (xk_file_read_stats) { char rs[400]; xk_file_read_stats(rs, sizeof rs); RLOG("  game reads (5 s):%s\n", rs); }
            }
            {   /* the city's model lookups by container in these 5 s (dpl_lod_hle.c) */
                extern void dpl_lookups_period(char *out, unsigned cap) __attribute__((weak));
                if (dpl_lookups_period) { char lk[1600]; dpl_lookups_period(lk, sizeof lk); RLOG("  model lookups (5 s):%s\n", lk); }
                RLOG("  flag 0x3E0048 = %08X; viewport clip %s, %.1f scissor changes a frame\n", X_M32(0x3E0048u),
                     g_vpclip ? "on" : "off", g_sc_changes / fr);
                g_sc_changes = 0;
                if (g_tex_clobbered) RLOG("  texture copies found changed in GPU memory so far: %u (copycheck)\n", g_tex_clobbered);
                RLOG("  vertex streams changed and given a new buffer: %.1f a frame%s\n", g_vc_renewed / fr, g_vc_inplace ? " (vcinplace=1: rewritten in place)" : "");
                g_vc_renewed = 0;
                { char sp[1600]; spool_state(sp, sizeof sp); RLOG("  streamer: %s\n", sp); }
                { static char gs[2400]; grid_state(gs, sizeof gs, 0); RLOG("  grid: %s\n", gs); }
                RLOG("  vertex programs a frame: latched = resident %.1f, stale %.1f%s, resident gone %.1f, not direct %.1f\n",
                     g_vsl_p[0] / fr, g_vsl_p[1] / fr, g_vsfix ? " (resident drawn)" : "", g_vsl_p[2] / fr, g_vsl_p[3] / fr);
                memset(g_vsl_p, 0, sizeof g_vsl_p);
                RLOG("  depth clip (the game's SetDepthClipPlanes, zclip=%d): %.1f draws clipped a frame, %.1f with nothing left; last window z/w %.5f-%.5f\n",
                     g_zclip, g_zclip_draws / fr, g_zclip_empty / fr, (double)g_zclip_last[0], (double)g_zclip_last[1]);
                g_zclip_draws = g_zclip_empty = 0;
                {   unsigned n[6], nz[6];                /* what the game sent in 5 s (xd3d.c), calls / non-zero */
                    xd3d_poly_offset_census(n, nz, 1);
                    RLOG("  depth bias (DECAL DEPTH BIAS %d, units %d slope %d): %.1f draws a frame with a polygon offset (decals %.1f, "
                         "tiles %.1f); last factor %g, units %g; "
                         "sent / non-zero in 5 s: fill enable %u/%u, line %u/%u, point %u/%u, factor %u/%u, bias %u/%u, ZBias %u/%u\n",
                         dpl_zbias, dpl_zbias_u, dpl_zbias_f, g_zbias_draws / fr, g_zbias_dec / fr, g_zbias_tile / fr,
                         (double)g_zbias_last[0], (double)g_zbias_last[1], n[2], nz[2], n[1], nz[1],
                         n[0], nz[0], n[3], nz[3], n[4], nz[4], n[5], nz[5]); }
                g_zbias_draws = g_zbias_dec = g_zbias_tile = 0;
                {   extern int dpl_vol2s; extern uint32_t dpl_vol2s_n[2]; static uint32_t v2l[2]; static unsigned v2d;   /* gxm105 */
                    const uint32_t v0 = dpl_vol2s_n[0], v1 = dpl_vol2s_n[1]; const unsigned vd = g_v2_n;
                    if (dpl_vol2s || v0 != v2l[0]) RLOG("  SHADOW SHAPES IN ONE PASS (gxm105, %s): %u frames in one pass, %u refused; %.1f volume draws a frame took both faces%s\n", dpl_vol2s ? "ON" : "off",
                         (unsigned)(v0 - v2l[0]), (unsigned)(v1 - v2l[1]), (vd - v2d) / fr, g_v2_bad ? "; [fail] a draw that is no volume came in the walk: off until the next start" : "");
                    v2l[0] = v0; v2l[1] = v1; v2d = vd; }
                RLOG("  shadow volume bias (gxm79, SHADOW VOLUME BIAS %d = %g Z24 steps): %.1f volume draws a frame moved\n",
                     dpl_vol_bias, dpl_vol_bias > 0 && dpl_vol_bias < 7 ? (double)k_vb[dpl_vol_bias] : 0.0,
                     __atomic_exchange_n(&g_vb_draws, 0u, __ATOMIC_RELAXED) / fr);
            }
            if (dpl_gxm_prof) RLOG("  attrs %.1f ms = record (ring + clear) %.1f + index range %.1f + inputs %.1f; on the render thread "
                 "(deferred inputs%s) %.1f + textures%s %.1f ms a frame\n", g_tp[1] / ms, g_tq[0] / ms, g_tq[1] / ms, g_tq[2] / ms,
                 g_defer_inputs ? "" : ": off", g_resolve_us / ms, g_defer_tex ? "" : " (off)", g_resolve_tex_us / ms);
            RLOG("  inputs made on the game's thread (not deferred): %.1f draws a frame (%.1f user-pointer), %.1f ms a frame; "
                 "user-pointer draws deferred: %.1f a frame (%.0f KB copied)\n",
                 g_nodefer_draws / fr, g_up_draws / fr, g_tq_up / ms, g_up_def_draws / fr, (double)g_up_def_bytes / 1024.0 / fr);
            g_tq_up = 0; g_up_draws = g_nodefer_draws = 0; g_up_def_draws = 0; g_up_def_bytes = 0;
            if (g_resolve_drop || g_repack_full)       /* gxm27: every 5 s while it happens (the lines above stop at 8) */
                RLOG("  [fail] deferred draws DROPPED: %.1f a frame (inputs could not be made); repack ring full %.1f times a frame "
                     "(%u KB a frame)\n", g_resolve_drop / fr, g_repack_full / fr, REPACK_PART >> 10);
            g_resolve_drop = g_repack_full = 0;
            {   extern unsigned xgl_cdram_lent_fails;
                if (g_rpo_conv || g_rpo_floor || g_rpo_cap || g_rpo_afail || xgl_cdram_lent_fails) {   /* gxm55 */
                    RLOG("  RING OVERFLOW TO CDRAM (gxm55, %s): %.1f conversions a frame (%.0f KB a frame) in %u frames, %u chunks; "
                         "refused at the %u MB CDRAM floor %u, at the %u MB a frame cap %u, CDRAM allocation failed %u; other CDRAM "
                         "allocations that failed while it was lent %u; CDRAM free %u KB\n", dpl_repack_cdram ? "on" : "OFF",
                         g_rpo_conv / fr, (double)g_rpo_bytes / 1024.0 / fr, g_rpo_frames, g_rpo_chunks, RPO_FLOOR >> 20, g_rpo_floor,
                         RPO_CAP >> 20, g_rpo_cap, g_rpo_afail, xgl_cdram_lent_fails, (unsigned)(vglMemFree(VGL_MEM_VRAM) >> 10));
                    g_rpo_conv = g_rpo_frames = g_rpo_chunks = g_rpo_floor = g_rpo_cap = g_rpo_afail = 0; g_rpo_bytes = 0;
                    xgl_cdram_lent_fails = 0;
                }
            }
            if (dpl_skip_undrawn || g_ud_seen)        /* gxm28 */
                RLOG("  UNDRAWN TARGET DRAWS %s: %u offscreen surfaces known; back-buffer draws reading one %.1f a frame, skipped %.1f\n",
                     dpl_skip_undrawn == 2 ? "ANY TEXTURE" : dpl_skip_undrawn ? "ALL TEXTURES" : "OFF", g_ud_n, g_ud_seen / fr, g_ud_skip / fr);
            g_ud_seen = g_ud_skip = 0;
            if (dpl_glow_real || g_glr_draws || g_glr_refused)   /* gxm31 */
                RLOG("  SPEED BLUR + GLOW REAL %s: %u targets; draws into them %.1f a frame, game-frame splits %.1f a frame, refused %.1f\n",
                     dpl_glow_real == 2 ? "ALL" : dpl_glow_real ? "SPEED BLUR" : "OFF", g_glr_n, g_glr_draws / fr, g_glr_splits / fr, g_glr_refused / fr);
            g_glr_draws = g_glr_splits = g_glr_refused = 0;
            if (dpl_own_glow | dpl_own_blur | (int)g_own_n[0])   /* gxm108 */
                RLOG("  GLOW %s, SPEED BLUR %s (gxm108, our own)%s: of 100 frames %.0f laid on the display (with blur %.0f, with glow %.0f), %.0f had the game's chain and stayed as they were (a menu, another PICTURE, below the blur's speed), the rest had none; "
                     "%.2f small passes a frame, no split; blur strength %.2f, glow strength %.2f, threshold %.0f\n", dpl_own_glow ? "ON" : "OFF", dpl_own_blur ? "ON" : "OFF", g_own_bad ? " [fail] no targets or shader" : "",
                     100.0 * g_own_n[0] / fr, 100.0 * g_own_n[1] / fr, 100.0 * g_own_n[2] / fr, 100.0 * g_own_n[3] / fr, (double)(g_own_n[1] + 2u * g_own_n[2]) / fr, (double)g_own.alpha, (double)g_own.add, (double)g_own.thr[0] * 255.0);
            memset(g_own_n, 0, sizeof g_own_n);
            g_resolve_us = g_resolve_tex_us = 0;
            memset(g_tq, 0, sizeof g_tq);
            RLOG("  draw setup on the %s thread (setuprt=%d)%s; %u programs; %u draws without a program, %u with constants cut (so far)\n",
                 g_setup_rt && g_rthread && g_defer_tex ? "render" : "game's", g_setup_rt, g_defer_tex ? "" : " - needs defertex=1",
                 g_nprogs, g_setup_rt_failed, g_setup_rt_trunc);
            if (dpl_atest_elide || g_ae_n[AE_CHECKED]) {   /* gxm46 */
                RLOG("  ALPHA TEST ELISION %s: %.1f draws a frame with a > / >= test checked, %.1f %s, %.1f waited for their variant; "
                     "kept: pixel shader %.1f, vertex alpha %.1f, texture %.1f, alpha too low %.1f\n",
                     dpl_atest_elide == 2 ? "COUNT" : dpl_atest_elide ? "on" : "off", g_ae_n[AE_CHECKED] / fr, g_ae_n[AE_ELIDED] / fr,
                     dpl_atest_elide == 2 ? "would be elided" : "elided", g_ae_n[AE_PENDING] / fr, g_ae_n[AE_PS] / fr, g_ae_n[AE_VS] / fr,
                     g_ae_n[AE_TEX] / fr, g_ae_n[AE_LOW] / fr);
                /* gxm48: its cost on the render thread (the checks' estimate = their timed mean x the draws checked) */
                RLOG("  ALPHA TEST ELISION cost (render thread): %.2f texture scans a frame, %.0f us a frame (%.0f KB a frame); "
                     "the checks ~%.0f us a frame, scans included (%u timed, %.2f us each)\n",
                     g_ae_scans / fr, (double)g_ae_scan_us / fr, (double)g_ae_scan_bytes / 1024.0 / fr,
                     g_ae_chk_t ? (double)g_ae_chk_us / g_ae_chk_t * (double)g_ae_n[AE_CHECKED] / fr : 0.0, g_ae_chk_t,
                     g_ae_chk_t ? (double)g_ae_chk_us / g_ae_chk_t : 0.0);
                memset(g_ae_n, 0, sizeof g_ae_n);
                g_ae_scan_us = g_ae_scan_bytes = g_ae_chk_us = 0; g_ae_scans = g_ae_chk_t = 0;
            }
            RLOG("  projective textures (gxm18, projw=%d: %s): of %u programs built so far, a stage read xy / w in t0 %u, t1 %u, "
                 "t2 %u, t3 %u; %u read a PROJECT2D stage plain\n", dpl_proj_written, dpl_proj_written ? "only where the vs writes w" :
                 "every PROJECT2D stage, as r336", g_pw_progs, g_pw_proj[0], g_pw_proj[1], g_pw_proj[2], g_pw_proj[3], g_pw_plain);
            RLOG("  vertex constants: %s, %.1f rows a draw recorded%s, %u mismatches (vsccheck)\n", g_vsc_delta ? "changed rows only (vscdelta=1)" : "whole window a draw",
                 g_vsc_recs ? (double)g_vsc_rows / g_vsc_recs : 0.0, g_vsc_check ? ", checked" : "", g_vsc_bad);
            g_vsc_rows = g_vsc_recs = 0;
            if (dpl_gxm_prof || g_vu_recs || g_vu_draws) {   /* gxm50 VERTEX UNIFORM CENSUS (RENDER THREAD PROFILER on); then
                                                                 the next block's hot set from this block's rows */
                char hot[200]; size_t ho = 0; hot[0] = 0;
                for (unsigned r = 0; r < 192u; ) {
                    if (!((g_vu_hot[r >> 5] >> (r & 31u)) & 1u)) { ++r; continue; }
                    unsigned e = r; while (e + 1u < 192u && ((g_vu_hot[(e + 1u) >> 5] >> ((e + 1u) & 31u)) & 1u)) ++e;
                    if (ho + 12u < sizeof hot) {
                        if (e > r) ho += (size_t)snprintf(hot + ho, sizeof hot - ho, "%s%u-%u", ho ? "," : "", r, e);
                        else ho += (size_t)snprintf(hot + ho, sizeof hot - ho, "%s%u", ho ? "," : "", r);
                    }
                    r = e + 1u;
                }
                RLOG("  VERTEX UNIFORM CENSUS (gxm50): %.1f uploads a frame, window %.1f rows a draw, the program reads %.1f (%.0f %% of "
                     "draws known); records: changed span %.1f rows, %.1f %% inside the last block's hot rows (%u: %s)%s\n",
                     g_vu_draws / fr, g_vu_draws ? (double)g_vu_win / g_vu_draws : 0.0, g_vu_draws ? (double)g_vu_read / g_vu_draws : 0.0,
                     g_vu_draws ? 100.0 * g_vu_known / g_vu_draws : 0.0, g_vu_recs ? (double)g_vu_span / g_vu_recs : 0.0,
                     g_vu_recs ? 100.0 * g_vu_inhot / g_vu_recs : 0.0, g_vu_hotn, ho ? hot : "none yet",
                     g_vsc_delta ? "" : " - the span needs vscdelta=1");
                memset(g_vu_hot, 0, sizeof g_vu_hot); g_vu_hotn = 0;
                for (unsigned r = 0; r < 192u; ++r)
                    if (g_vu_recs && (uint64_t)g_vu_row[r] * 10u >= g_vu_recs) { g_vu_hot[r >> 5] |= 1u << (r & 31u); g_vu_hotn++; }
                memset(g_vu_row, 0, sizeof g_vu_row);
                g_vu_recs = g_vu_inhot = g_vu_draws = g_vu_known = 0; g_vu_win = g_vu_read = g_vu_span = 0;
            }
            if (dpl_hdmodels || g_hd_n[0]) {                         /* port (12-26) */
                RLOG("  HD MODELS %d (port 12-26): file %s; the game's draws replaced %.1f a frame, by %.1f draws of ours with %.0f triangles%s\n", dpl_hdmodels,
                     dpl_hd_state() == 2 ? "read" : dpl_hd_state() < 0 ? "missing or not usable ([fail] above)" : "not read yet", g_hd_n[0] / fr, g_hd_n[1] / fr, g_hd_n[2] / fr, g_hd_n[3] ? " - [fail] some were not drawn" : "");
                memset(g_hd_n, 0, sizeof g_hd_n);
            }
            if (dpl_car_env || g_env_n) {
                unsigned cp_ = 0, cs_ = 0;
                for (unsigned i_ = 0; i_ < g_nprogs; ++i_) if (g_progs[i_].at & CAR_BIT) { cp_++; cs_ += g_progs[i_].stand; }
                RLOG("  CAR REFLECTIONS %d (port 12-26): car draws %.1f a frame, copies %.2f a frame; programs %u, %u of them still the game's%s\n", dpl_car_env, g_env_n / fr, g_env_copies / fr, cp_, cs_, g_env_bad ? " - [fail] no copy (above)" : "");
                g_env_n = g_env_copies = 0u;
            }
            if (dpl_road_refl || dpl_rain || g_wet_n) {              /* gxm93 */
                RLOG("  ROAD REFLECTIONS %d (gxm93): road records drawn wet %.1f a frame, copies %.2f a frame, strength %s%s\n", dpl_road_refl, g_wet_n / fr, g_wet_copies / fr,
                     dpl_road_str ? "STRONG" : "LIGHT",
                     g_wet_bad ? " - [fail] no copy (above)" : "");
                RLOG("  ROAD REFLECTIONS, night draws with a gloss mask a frame: road (12h) %.1f, water (02h) %.1f, buildings (0Ah) %.1f, other %.1f (last %02Xh), road blended %.1f\n",
                     g_wet_k[0] / fr, g_wet_k[1] / fr, g_wet_k[2] / fr, g_wet_k[3] / fr, g_wet_odd, g_wet_k[4] / fr);
                unsigned wp_ = 0, ws_ = 0;                   /* gxm99 */
                for (unsigned i_ = 0; i_ < g_nprogs; ++i_) if (g_progs[i_].at & WET_BIT) { wp_++; ws_ += g_progs[i_].stand; }
                RLOG("  WET GROUND + RAIN (gxm97): WEATHER %d (now %d; 1 rain, 2 snow), %s; draws a frame: pavement wet %.1f, ground left dry by its colour %.1f, sky %.1f; streak records %.2f, drawn %.2f, no camera %u; wet programs %u, %u of them still drawn dry while they compile\n",
                     dpl_rain, dpl_rain_live, dpl_wet_old == 2 ? "the new wet shader, projected (gxm99)" : dpl_wet_old ? "R479's wet shader for WET ROAD" : "the new wet shader, divided (gxm99)", g_rain_k[0] / fr, g_rain_k[1] / fr, g_rain_k[2] / fr, g_rain_k[3] / fr,
                     g_rain_n / fr, g_rain_noview, wp_, ws_);
                RLOG("  WHEEL SPRAY + TRACKS %d (gxm101; snow on the ground %d of 0..3, water %d, snow %d of 0..2): cars looked at %.1f a frame, %.1f us a look; a frame: mark draws %.2f, specks made %.1f, sent to the GPU %.0f; mark pieces so far %u / %u\n",
                     dpl_wheel_fx, dpl_snow_lvl, dpl_splash_rain, dpl_splash_snow, g_wx_fr ? (double)g_wx_carn / g_wx_fr : 0.0, g_wx_un ? (double)g_wx_us / g_wx_un : 0.0, g_wt_n / fr, g_wp_n / fr, g_wp_v / fr, g_wt_at[0], g_wt_at[1]);
                if (dpl_pic_live) RLOG("  MOVIE LIGHT %d, SATURATION %d, NIGHT LIGHT %d (port 12-26; the last two 0..4, 2 the game's): by day %.2f, the night's middle %+.2f, sky draws %.1f a frame, frames through the last copy %.2f a frame%s\n",
                                       dpl_movie_light, dpl_saturation, dpl_night_light, dpl_movie_live ? dpl_movie_k : -1.0f, dpl_night_mid, g_rain_k[2] / fr, g_own_n[0] / fr, g_own_nomovie ? " - [fail] no picture curve (above)" : "");
                if (dpl_car_mirror) RLOG("  CARS IN THE WET ROAD 1 (gxm102): %.2f faces a frame, %.1f us a frame on the render thread\n", g_cm_faces / fr, g_cm_un ? (double)g_cm_us / g_cm_un : 0.0);
                g_cm_faces = g_cm_us = g_cm_un = 0u;
                g_wx_carn = g_wx_fr = g_wx_us = g_wx_un = g_wt_n = g_wp_n = g_wp_v = 0u;
                memset(g_rain_k, 0, sizeof g_rain_k); g_rain_n = g_rain_noview = 0u;
                g_wet_n = g_wet_copies = 0; memset(g_wet_k, 0, sizeof g_wet_k); g_wet_odd = 0u;
            }
            {   unsigned wait_ = 0, keyed_ = 0;                  /* gxm96 */
                for (unsigned i_ = 0; i_ < g_nprogs; ++i_) if (g_progs[i_].at & FOG_KEYS) { keyed_++; wait_ += g_progs[i_].stand; }
                RLOG("  FOG KEYED %d (gxm96): draws a frame with the fog factor %.1f, without fog %.1f, table modes %.1f (0 expected); %u keyed programs, %u of them still drawn by today's while they compile\n",
                     dpl_fog_key, g_fk_n[1] / fr, g_fk_n[2] / fr, g_fk_n[0] / fr, keyed_, wait_);
                memset(g_fk_n, 0, sizeof g_fk_n);
            }
            if (dpl_ps_fastprec || g_psf_look[1]) {      /* gxm92 PIXEL SHADERS FAST */
                RLOG("  PIXEL SHADERS FAST %d (gxm92): program lookups %.1f a frame with fast pixel programs, %.1f full precision "
                     "(%.1f of them linear-stage programs, kept full by design)\n", dpl_ps_fastprec, g_psf_look[1] / fr, g_psf_look[0] / fr,
                     g_psf_lin / fr);
                g_psf_look[0] = g_psf_look[1] = g_psf_lin = 0;
            } else g_psf_look[0] = 0;
            if (dpl_vs_remap || g_vr_progs || g_vr_draws) {   /* gxm58 B2 */
                RLOG("  VERTEX CONSTANTS PACKED %d (gxm58; map block %s): programs packed %u (window %u rows -> %u), kept whole %u; packed draws "
                     "%.1f a frame, %.1f rows a draw uploaded\n", dpl_vs_remap,
                     g_vu_state > 0 ? "on the heap" : g_vu_state < 0 ? "FAILED: packing off" : "not made yet", g_vr_progs, g_vr_rows_in, g_vr_rows_out, g_vr_kept,
                     g_vr_draws / fr, g_vr_draws ? (double)g_vr_up_rows / g_vr_draws : 0.0);
                g_vr_draws = g_vr_up_rows = 0;
            }
            if (g_lc_n) {                                 /* gxm61 LEAN CENSUS (profiler on) */
                const double n_ = g_lc_n;
                RLOG("  LEAN CENSUS (gxm61, profiler on; records byte-identical to the last record, 1024 a 4096 sampled): %u records; "
                     "all 4 texture requests %.1f %%, the state %.1f %% (decal-bias draws %u apart), fog / fogp / rect / atest %.1f %%, "
                     "all three %.1f %%; texture stages the same %.1f %% of %u (P8 / glow, never the same: %u)\n", g_lc_n,
                     100.0 * g_lc_tex4 / n_, 100.0 * g_lc_st / n_, g_lc_zb, 100.0 * g_lc_fx / n_, 100.0 * g_lc_all / n_,
                     g_lc_stages ? 100.0 * g_lc_stage_same / g_lc_stages : 0.0, g_lc_stages, g_lc_never);
                {   /* gxm65: the same records against tables of the values seen */
                    double p_[LI_N][2];
                    for (unsigned k_ = 0; k_ < LI_N; ++k_)
                        for (unsigned z_ = 0; z_ < 2u; ++z_)
                            p_[k_][z_] = 100.0 * g_li_hit[k_][z_] / (k_ == LI_STAGE ? (g_lc_stages ? (double)g_lc_stages : 1.0) : n_);
                    RLOG("  LEAN CENSUS BY MATERIAL (gxm65; the value seen before, in a table of 256 / 2048, emptied each period): all 4 "
                         "texture requests %.1f / %.1f %%, the state %.1f / %.1f %%, fog / fogp / rect / atest %.1f / %.1f %%, all three "
                         "%.1f / %.1f %%, a texture stage %.1f / %.1f %%; distinct values: %u, %u, %u, %u, %u\n",
                         p_[LI_T4][0], p_[LI_T4][1], p_[LI_ST][0], p_[LI_ST][1], p_[LI_FX][0], p_[LI_FX][1], p_[LI_ALL][0], p_[LI_ALL][1],
                         p_[LI_STAGE][0], p_[LI_STAGE][1], g_li_fill[LI_T4][1], g_li_fill[LI_ST][1], g_li_fill[LI_FX][1],
                         g_li_fill[LI_ALL][1], g_li_fill[LI_STAGE][1]);
                    memset(g_li_hit, 0, sizeof g_li_hit);
                    __atomic_store_n(&g_li_clear, 1, __ATOMIC_RELAXED);
                }
                g_lc_n = g_lc_tex4 = g_lc_st = g_lc_fx = g_lc_all = g_lc_stages = g_lc_stage_same = g_lc_never = g_lc_zb = 0;
            }
            if (g_sp_n[0] || g_sp_n[1]) {                 /* gxm62 SUB-SPLIT (profiler on) */
                const double s0 = g_sp_n[0] ? g_sp_n[0] : 1.0, s1 = g_sp_n[1] ? g_sp_n[1] : 1.0, tn = g_gp_timer_ns / 1000.0;
                const double mk = (g_sp_n[0] + g_sp_n[1]) ? (double)g_sp_marks / (g_sp_n[0] > g_sp_n[1] ? g_sp_n[0] : g_sp_n[1]) : 0.0;
                char ck[200]; unsigned o = 0; ck[0] = 0;
                static const char *const kn[SPK_N] = { "fast", "samples", "hash", "changed", "new" };
                for (unsigned k = 0; k < SPK_N; ++k)
                    o += (unsigned)snprintf(ck + o, sizeof ck - o, "%s%s %.2f/%.2f", k ? ", " : "", kn[k],
                                            g_sp_ckn[k] ? (double)g_sp_ck[k] / g_sp_ckn[k] : 0.0, g_sp_ckn[k] / s1);
                RLOG("  SUB-SPLIT (gxm62, profiler on, 1 draw in 16; us a timed draw, each mark ~%.2f us of timer, %.1f marks a draw = "
                     "~%.2f us a draw on average): setup %.2f (%u) = constants %.2f, late inputs %.2f, program key %.2f, program lookup %.2f, "
                     "rest %.2f | inputs %.2f (%u) = index scan %.2f, attr scan %.2f, guest span %.2f, cache probe %.2f, cache check %.2f "
                     "(us a check / checks a draw: %s), input loop %.2f, rest %.2f; streams a draw %.2f\n", tn, mk, mk * tn / 16.0,
                     g_sp_stage[0] / s0, g_sp_n[0], g_sp[SP_CONST] / s0, g_sp[SP_LATE] / s0, g_sp[SP_KEY] / s0, g_sp[SP_LOOKUP] / s0,
                     g_sp[SP_SREST] / s0, g_sp_stage[1] / s1, g_sp_n[1], g_sp[SP_SCAN] / s1, g_sp[SP_ATTRS] / s1, g_sp[SP_SPAN] / s1,
                     g_sp[SP_PROBE] / s1, g_sp[SP_CHECK] / s1, ck, g_sp[SP_ILOOP] / s1, g_sp[SP_IREST] / s1, g_sp_streams / s1);
                memset(g_sp, 0, sizeof g_sp); memset(g_sp_stage, 0, sizeof g_sp_stage); memset(g_sp_ck, 0, sizeof g_sp_ck);
                memset(g_sp_ckn, 0, sizeof g_sp_ckn); g_sp_n[0] = g_sp_n[1] = 0; g_sp_marks = g_sp_streams = 0;
            }
            {   const uint32_t n0 = __atomic_exchange_n(&g_rqfull_n[0], 0u, __ATOMIC_RELAXED), n1 = __atomic_exchange_n(&g_rqfull_n[1], 0u, __ATOMIC_RELAXED);
                const uint32_t u0 = __atomic_exchange_n(&g_rqfull_us[0], 0u, __ATOMIC_RELAXED), u1 = __atomic_exchange_n(&g_rqfull_us[1], 0u, __ATOMIC_RELAXED);
                if (n0 || n1)                            /* gxm58 D-POLL */
                    RLOG("  RECORD RING FULL (gxm58 D-POLL): the game's thread %.1f waits a frame (%.2f ms), the region thread %.1f (%.2f ms)\n",
                         n0 / fr, u0 / 1000.0 / fr, n1 / fr, u1 / 1000.0 / fr);
            }
            if (dpl_bounds_drop || g_bd_n[BD_TESTED]) {   /* gxm51 */
                unsigned dr = 0;
                for (unsigned k = 1; k < 6u; ++k) dr += g_bd_pl[k];
                char bt[112] = "";
                if (g_bd_t_n) snprintf(bt, sizeof bt, "; test %.2f us a draw (%u timed, RENDER THREAD PROFILER), ~%.0f us a frame",
                                       (double)g_bd_t_us / g_bd_t_n, g_bd_t_n, (double)g_bd_t_us / g_bd_t_n * g_bd_n[BD_TESTED] / fr);
                RLOG("  BOUNDS DROP %d (%s): tested %.1f draws a frame, %s %.1f (left %.1f right %.1f top %.1f bottom %.1f behind %.1f); "
                     "kept: inside or not provable %.1f, not in the map %.1f, never class %.1f, other target %.1f, points / lines %.1f, "
                     "packed position %.1f, no box %.1f, rows %.1f, viewport rounding %.1f; boxes made %.1f a frame%s\n",
                     dpl_bounds_drop, dpl_bounds_drop == 1 ? "drop" : dpl_bounds_drop == 2 ? "COUNT" : "off",
                     g_bd_n[BD_TESTED] / fr, dpl_bounds_drop == 1 ? "dropped" : "would drop", dr / fr,
                     g_bd_pl[1] / fr, g_bd_pl[2] / fr, g_bd_pl[3] / fr, g_bd_pl[4] / fr, g_bd_pl[5] / fr,
                     g_bd_n[BD_INSIDE] / fr, g_bd_n[BD_UNMAPPED] / fr, g_bd_n[BD_NEVER] / fr, g_bd_n[BD_OTHER_RT] / fr, g_bd_n[BD_PRIM] / fr,
                     g_bd_n[BD_PACKED] / fr, g_bd_n[BD_NOBOX] / fr, g_bd_n[BD_ROWS] / fr, g_bd_n[BD_VP] / fr, g_bd_n[BD_BOXES] / fr, bt);
                rb_report(fr);                           /* gxm89 REFERENCED BOX */
                if (dpl_gxm_prof && (g_bd_k_n[0] | g_bd_k_n[1] | g_bd_k_n[2] | g_bd_k_n[3])) {   /* gxm59 */
                    double k_[4];
                    for (unsigned k = 0; k < 4u; ++k) k_[k] = g_bd_k_n[k] ? (double)g_bd_k_us[k] / g_bd_k_n[k] : 0.0;
                    char cl[480]; unsigned o = 0; cl[0] = 0;
                    for (unsigned k = 0; k < 16u && o + 48u < sizeof cl; ++k) if (g_bd_cn[k][0] || g_bd_cn[k][1])
                        o += (unsigned)snprintf(cl + o, sizeof cl - o, " %06X %.1f/%.1f",
                                                k < sizeof k_bd_map / sizeof k_bd_map[0] ? (unsigned)k_bd_map[k].vs : 0u, g_bd_cn[k][0] / fr, g_bd_cn[k][1] / fr);
                    RLOG("  BOUNDS DROP SPLIT (gxm59, profiler on; us a timed sample, one clock pair each): whole bd_test %.2f (%u), the chain "
                         "%.2f (%u), the drop test %.2f (%u), an empty clock pair %.2f (%u); less the pair: whole %.2f, chain %.2f, test %.2f; by "
                         "class, reached the chain / dropped a frame:%s\n", k_[0], g_bd_k_n[0], k_[1], g_bd_k_n[1], k_[2], g_bd_k_n[2], k_[3],
                         g_bd_k_n[3], k_[0] - k_[3], k_[1] - k_[3], k_[2] - k_[3], o ? cl : " none");
                }
                if (dpl_bd_wdtime || g_wd_all[0] || g_wd_all[1] || g_wd_leak) {   /* gxm85 WOULD-DROP TIME */
                    const double e_ = g_wd_e_n ? (double)g_wd_e_us / g_wd_e_n : 0.0, w0 = g_wd_n[0] ? (double)g_wd_us[0] / g_wd_n[0] : 0.0,
                                 w1 = g_wd_n[1] ? (double)g_wd_us[1] / g_wd_n[1] : 0.0, a0 = g_wd_all[0] / fr, a1 = g_wd_all[1] / fr;
                    const double s0 = w0 > e_ ? w0 - e_ : 0.0, s1 = w1 > e_ ? w1 - e_ : 0.0;
                    if (dpl_bd_wdtime && dpl_bounds_drop != 2) RLOG("  [fail] WOULD-DROP TIME is on but BOUNDS DROP is %d, not COUNT (2): nothing is timed\n", dpl_bounds_drop);
                    if (g_wd_leak) RLOG("  [fail] WOULD-DROP TIME: %u timed draws never reached their end (the times are not right)\n", g_wd_leak);
                    RLOG("  BOUNDS DROP WOULD-DROP TIME (gxm85, COUNT; 1 in 8 timed, us from the test to the draw's end): whole way %.2f us (%u timed; "
                         "%.1f a frame), series short way %.2f us (%u timed; %.1f a frame), given back %u; an empty clock pair %.2f us (%u); less the pair: "
                         "whole %.2f, short %.2f -> ~%.0f us a frame on the render thread; series heads that would drop %.1f a frame, %.1f members "
                         "behind them (with DROP these go the whole way)\n", w0, g_wd_n[0], a0, w1, g_wd_n[1], a1, g_wd_lost, e_, g_wd_e_n, s0, s1,
                         s0 * a0 + s1 * a1, g_wd_heads / fr, g_wd_hmem / fr);
                    memset(g_wd_us, 0, sizeof g_wd_us); memset(g_wd_n, 0, sizeof g_wd_n); memset(g_wd_all, 0, sizeof g_wd_all);
                    g_wd_e_us = 0; g_wd_e_n = g_wd_lost = g_wd_leak = g_wd_heads = g_wd_hmem = 0;
                }
                memset(g_bd_k_us, 0, sizeof g_bd_k_us); memset(g_bd_k_n, 0, sizeof g_bd_k_n); memset(g_bd_cn, 0, sizeof g_bd_cn);   /* gxm59 */
                memset(g_bd_n, 0, sizeof g_bd_n); memset(g_bd_pl, 0, sizeof g_bd_pl); g_bd_t_us = 0; g_bd_t_n = 0;
            }
            if (g_shq_n || g_shq_refused || g_shq_badk || g_shq_noprog) {   /* gxm54 */
                RLOG("  FAST SHADOWS (gxm54): shadow quads %.2f a frame (K %.3f %.3f %.3f), refused %u (not the game's frame), "
                     "K not finite %u, no program %u\n", g_shq_n / fr, (double)g_shq_k[0], (double)g_shq_k[1], (double)g_shq_k[2],
                     g_shq_refused, g_shq_badk, g_shq_noprog);
                g_shq_n = g_shq_refused = g_shq_badk = g_shq_noprog = 0;
            }
            {   extern uint32_t xd3d_vsc_rows_same __attribute__((weak)), xd3d_vsc_rows_set __attribute__((weak));
                extern int xd3d_vsc_dedup __attribute__((weak));
                if (&xd3d_vsc_rows_same && &xd3d_vsc_rows_set) {
                    RLOG("  vertex constant uploads: %.0f rows a frame written, %.0f dropped as unchanged (vscdedup=%d)\n",
                         xd3d_vsc_rows_set / fr, xd3d_vsc_rows_same / fr, &xd3d_vsc_dedup ? xd3d_vsc_dedup : -1);
                    xd3d_vsc_rows_same = xd3d_vsc_rows_set = 0;
                }
            }
            {   /* the game's update (0x135000) and render frame (0x248EE0) by call site: the decomp session's timed
                 * replacements (dpl/decomp/dpl_frame_hle.c), ms a call; absent unless they are in profile.json */
                extern uint64_t dpl_update_us[] __attribute__((weak)), dpl_render_us[] __attribute__((weak));
                extern uint32_t dpl_update_frames __attribute__((weak)), dpl_render_frames __attribute__((weak));
                extern const char *const dpl_update_names[] __attribute__((weak)), *const dpl_render_names[] __attribute__((weak));
                extern uint64_t dpl_tick_us[] __attribute__((weak)), dpl_veh_us[] __attribute__((weak));
                extern uint32_t dpl_tick_frames __attribute__((weak)), dpl_veh_frames __attribute__((weak));
                extern const char *const dpl_tick_names[] __attribute__((weak)), *const dpl_veh_names[] __attribute__((weak));
                extern uint32_t dpl_veh_updates __attribute__((weak)), dpl_veh_listed __attribute__((weak)), dpl_veh_checked __attribute__((weak));
                if (dpl_veh_us && &dpl_veh_frames && dpl_veh_frames && &dpl_veh_updates) {   /* before the table resets it */
                    double vf = (double)dpl_veh_frames, per = (double)(dpl_veh_us[4] + dpl_veh_us[5] + dpl_veh_us[7]);
                    RLOG("  vehicles: %.1f updated a frame (%.1f listed, %.1f checked), %.2f ms a vehicle\n", dpl_veh_updates / vf,
                         dpl_veh_listed / vf, dpl_veh_checked / vf, dpl_veh_updates ? per / 1000.0 / (double)dpl_veh_updates : 0.0);
                    dpl_veh_updates = dpl_veh_listed = dpl_veh_checked = 0;
                }
                struct { uint64_t *us; uint32_t *fr; const char *const *nm; const char *what; unsigned slots; } tb[4] = {
                    { dpl_update_us, &dpl_update_frames, dpl_update_names, "game update", 16 },
                    { dpl_tick_us, &dpl_tick_frames, dpl_tick_names, "second tick (0x134E50)", 32 },
                    { dpl_veh_us, &dpl_veh_frames, dpl_veh_names, "vehicle manager", 16 },
                    { dpl_render_us, &dpl_render_frames, dpl_render_names, "render frame", 16 } };
                for (unsigned t = 0; t < 4; ++t) {
                    if (!tb[t].us || !tb[t].fr || !tb[t].nm || !*tb[t].fr) continue;
                    char line[1500]; unsigned n = 0; double sum = 0, f = (double)*tb[t].fr * 1000.0;
                    for (unsigned i = 0; i < tb[t].slots; ++i) sum += (double)tb[t].us[i];
                    n += (unsigned)snprintf(line + n, sizeof line - n, "  %s %.1f ms a call (%u calls):", tb[t].what, sum / f, *tb[t].fr);
                    for (unsigned i = 0; i < tb[t].slots && n + 64 < sizeof line; ++i)
                        if (tb[t].us[i] * 20u >= (uint64_t)*tb[t].fr * 1000u)          /* >= 0.05 ms a call */
                            n += (unsigned)snprintf(line + n, sizeof line - n, " | %s %.1f", tb[t].nm[i], (double)tb[t].us[i] / f);
                    RLOG("%s\n", line);
                    memset(tb[t].us, 0, tb[t].slots * sizeof(uint64_t)); *tb[t].fr = 0;
                }
                extern void xk_os_fiber_stats(char *out, unsigned cap) __attribute__((weak));
                if (xk_os_fiber_stats) { char fs[400]; xk_os_fiber_stats(fs, sizeof fs); RLOG("  core 0: %s\n", fs); }
                {   /* the main loop (decomp DplMainLoop 0x1DBBA0): the time the game's timers got, and the cap */
                    extern float dpl_tick_cap_s __attribute__((weak)), dpl_frame_dt_s __attribute__((weak)), dpl_frame_raw_dt_s __attribute__((weak));
                    extern uint32_t dpl_main_frames __attribute__((weak)), dpl_main_paused __attribute__((weak)), dpl_main_capped __attribute__((weak));
                    /* gxm35: the counts since the last printed line, as differences: the game thread is the counters' only
                     * writer (they used to be zeroed here, from the render thread, losing its increments in between). As
                     * before, a stretch with no timed frame prints nothing and its capped / paused passes go into the next line. */
                    static uint32_t s_mf, s_mc, s_mp;   /* the counters at the last printed line */
                    /* gxm40: Recchain's REAL-TIME GAME SPEED counters (src/dpl_tick60_hle.c), differences as above; the clause is
                     * left out while the build has no such counters. The ticks a frame at the boot's tick rate: dpl_tick60 = 1
                     * (60 HZ GAME TICKS, set at boot) ticks at 60 Hz, else 120. */
                    extern uint32_t dpl_main_rt_draws __attribute__((weak)), dpl_main_rt_dropped __attribute__((weak));
                    extern int dpl_tick60 __attribute__((weak));
                    static uint32_t s_rd, s_rx;
                    if (&dpl_main_frames) {
                        const uint32_t mf = __atomic_load_n(&dpl_main_frames, __ATOMIC_RELAXED);
                        const uint32_t mc = __atomic_load_n(&dpl_main_capped, __ATOMIC_RELAXED);
                        const uint32_t mp = __atomic_load_n(&dpl_main_paused, __ATOMIC_RELAXED);
                        if (mf != s_mf) {
                            const unsigned hz = &dpl_tick60 && dpl_tick60 ? 60u : 120u;
                            char rt_[64] = "";
                            if (&dpl_main_rt_draws && &dpl_main_rt_dropped) {
                                const uint32_t rd = __atomic_load_n(&dpl_main_rt_draws, __ATOMIC_RELAXED);
                                const uint32_t rx = __atomic_load_n(&dpl_main_rt_dropped, __ATOMIC_RELAXED);
                                snprintf(rt_, sizeof rt_, ", real-time: %u draws moved, %u dropped", rd - s_rd, rx - s_rx);
                                s_rd = rd; s_rx = rx;
                            }
                            RLOG("  main loop: last frame dt %.3f s (raw %.3f), cap %.3f s; %u frames, %u capped, %u paused (~%.1f ticks a frame at %u Hz)%s\n",
                                 (double)dpl_frame_dt_s, (double)dpl_frame_raw_dt_s, (double)dpl_tick_cap_s, mf - s_mf, mc - s_mc,
                                 mp - s_mp, (double)dpl_frame_dt_s * (double)hz, hz, rt_);
                            s_mf = mf; s_mc = mc; s_mp = mp;
                        }
                    }
                }
                if (g_vtdump && g_split_fd < 0) {      /* vtdump=1: every split table's sites too (closed after the last) */
                    g_split_fd = sceIoOpen("ux0:data/DPLVita/splitdump.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
                    if (g_split_fd < 0) RLOG("splitdump: can't write splitdump.txt (0x%08X)\n", (unsigned)g_split_fd);
                    else { char hl[96]; int k = snprintf(hl, sizeof hl, "# frame %u: table site name us calls (this 5 s period)\n", g_frame);
                           sceIoWrite(g_split_fd, hl, (SceSize)k); }
                }
                split_report(SPLIT_ARGS(t53ce0), fr); split_report(SPLIT_ARGS(t51370), fr); split_report(SPLIT_ARGS(t8fe00), fr); split_report(SPLIT_ARGS(t22b850), fr);
                {   /* the traffic spawner 0x51370 (physics 13): its events a frame (the tick split's counters; a rejection
                     * by reason is the difference of two, the names file says which), and the hoist's counters */
                    extern uint32_t dpl_t51370_ev[] __attribute__((weak)), dpl_spawn_hoist_n[] __attribute__((weak));
                    extern const char *const dpl_t51370_ev_names[] __attribute__((weak));
                    extern const unsigned dpl_t51370_evs __attribute__((weak));
                    extern int dpl_spawn_hoist __attribute__((weak));
                    static uint32_t ev_last[32], ho_last[4];
                    if (dpl_t51370_ev && dpl_t51370_ev_names && &dpl_t51370_evs) {
                        char line[900]; unsigned o = 0, any = 0;
                        o += (unsigned)snprintf(line, sizeof line, "  spawner 0x51370 events a frame:");
                        for (unsigned i = 0; i < dpl_t51370_evs && i < 32u && o + 48 < sizeof line; ++i) {
                            const uint32_t d = dpl_t51370_ev[i] - ev_last[i]; ev_last[i] = dpl_t51370_ev[i];
                            if (d) any = 1;
                            o += (unsigned)snprintf(line + o, sizeof line - o, " | %s %.1f", dpl_t51370_ev_names[i] ? dpl_t51370_ev_names[i] : "?", d / fr);
                        }
                        if (any) RLOG("%s\n", line);
                    }
                    if (dpl_spawn_hoist_n && &dpl_spawn_hoist && dpl_spawn_hoist) {
                        uint32_t d[4];
                        for (unsigned i = 0; i < 4; ++i) { d[i] = dpl_spawn_hoist_n[i] - ho_last[i]; ho_last[i] = dpl_spawn_hoist_n[i]; }
                        RLOG("  spawn hoist a frame: %.1f agent-loop calls, %.1f checks replayed, %.1f exit re-runs, %.1f run on a failed check\n",
                             d[0] / fr, d[1] / fr, d[2] / fr, d[3] / fr);
                    }
                }
                split_report(SPLIT_ARGS(tv_c4), fr); split_report(SPLIT_ARGS(tv_2502a0), fr); split_report(SPLIT_ARGS(tv_251130), fr);
                split_report(SPLIT_ARGS(tv_250f80), fr); split_report(SPLIT_ARGS(tv_2513c0), fr); split_report(SPLIT_ARGS(tv_2506b0), fr);
                split_report(SPLIT_ARGS(tv_cull), fr); split_report(SPLIT_ARGS(tv_2519c0), fr);   /* the 16-slot view call 0x2519C0 */
                split_report(SPLIT_ARGS(tv_24afcb), fr); split_report(SPLIT_ARGS(tv_2559f5), fr);   /* inside sort+passes+draws */
                split_report(SPLIT_ARGS(tv_24aa2f), fr);
                {   /* the draw routines' own steps (decomp drawrun, opt-in dpl_draw_timing, set with split=) */
                    extern uint64_t dpl_draw_us[16] __attribute__((weak));
                    extern uint32_t dpl_draw_timing __attribute__((weak)), dpl_draw_count __attribute__((weak)), dpl_draw_runs __attribute__((weak));
                    extern const char *const dpl_draw_names[16] __attribute__((weak));
                    if (dpl_draw_us && dpl_draw_names && &dpl_draw_timing && dpl_draw_timing) {
                        char line[1100];
                        unsigned o = (unsigned)snprintf(line, sizeof line, "  draw steps (%.1f runs, %.1f draws a frame):",
                                                        dpl_draw_runs / fr, dpl_draw_count / fr);
                        for (unsigned i = 0; i < 16 && o + 64 < sizeof line; ++i)
                            if (dpl_draw_us[i]) o += (unsigned)snprintf(line + o, sizeof line - o, " | %s %.2f", dpl_draw_names[i], (double)dpl_draw_us[i] / 1000.0 / fr);
                        RLOG("%s\n", line);
                        memset(dpl_draw_us, 0, 16 * sizeof *dpl_draw_us); dpl_draw_count = dpl_draw_runs = 0;
                    }
                }
                split_report(SPLIT_ARGS(t44930), fr); split_report(SPLIT_ARGS(t427f0), fr);         /* under 0x53CE0 (section 28) */
                split_report(SPLIT_ARGS(t7b660), fr); split_report(SPLIT_ARGS(t8cfa0), fr);         /* under 0x8FE00 */
                split_report(SPLIT_ARGS(t22af40), fr); split_report(SPLIT_ARGS(t151dc0), fr);       /* update slots 2 / 3 (r148) */
                split_report_all(SPLIT_ARGS(tupd14), fr);                                           /* gxm43: under 0x151DC0 (upd14split); gxm44: every site */

                split_report(SPLIT_ARGS(trec_24a854), fr); split_report(SPLIT_ARGS(trec_24d0af), fr); split_report(SPLIT_ARGS(trec_25e080), fr);
                split_report(SPLIT_ARGS(trec_25e200), fr); split_report(SPLIT_ARGS(trec_25ccd0), fr); split_report(SPLIT_ARGS(trec_269ee0), fr);
                {   /* the vehicle part draw's probes (decomp section 34): counts always, times with DPL_PROBE_TIMING; deltas */
                    extern uint32_t dpl_vehpart_direct __attribute__((weak)), dpl_vehpart_ring __attribute__((weak)),
                        dpl_vehpart_flush __attribute__((weak)), dpl_vehpart_lightsample __attribute__((weak)),
                        dpl_vehpart_lightcell __attribute__((weak)), dpl_vehpart_lightfill __attribute__((weak)),
                        dpl_vehpart_lightboxes __attribute__((weak)), dpl_vehpart_matcompute __attribute__((weak));
                    extern uint64_t dpl_vehpart_us_light __attribute__((weak)), dpl_vehpart_us_fill __attribute__((weak)),
                        dpl_vehpart_us_boxes __attribute__((weak)), dpl_vehpart_us_matrix __attribute__((weak)),
                        dpl_vehpart_us_desc __attribute__((weak)), dpl_vehpart_us_draw __attribute__((weak)),
                        dpl_vehpart_us_flush __attribute__((weak));
                    if (&dpl_vehpart_direct) {
                        static uint32_t lc[8]; static uint64_t lt[7];
                        uint32_t c8[8] = { dpl_vehpart_direct, dpl_vehpart_ring, dpl_vehpart_flush, dpl_vehpart_lightsample,
                                           dpl_vehpart_lightcell, dpl_vehpart_lightfill, dpl_vehpart_lightboxes, dpl_vehpart_matcompute };
                        uint64_t t7[7] = { dpl_vehpart_us_light, dpl_vehpart_us_fill, dpl_vehpart_us_boxes, dpl_vehpart_us_matrix,
                                           dpl_vehpart_us_desc,
                                           /* r203: the draw / flush vcalls are the part draw's probe sites 4 / 5 */
                                           &dpl_tveh_18a1c0_us ? dpl_tveh_18a1c0_us[4] : 0, &dpl_tveh_18a1c0_us ? dpl_tveh_18a1c0_us[5] : 0 };
                        double d[8], t[7];
                        for (unsigned k = 0; k < 8; ++k) { d[k] = (c8[k] - lc[k]) / fr; lc[k] = c8[k]; }
                        /* 0-4 are running totals (deltas); 5-6, the probe sites, are this period's already: split_report
                         * zeroes the tveh_18a1c0 arrays after each line (r213: the deltas of two periods were printed) */
                        for (unsigned k = 0; k < 7; ++k) { t[k] = (double)(k >= 5 ? t7[k] : t7[k] - lt[k]) / 1000.0 / fr; lt[k] = t7[k]; }
                        RLOG("  vehicle parts a frame: %.1f direct, %.1f ring, %.1f flushes; light samples %.1f, cells %.1f, refills %.1f, "
                             "boxes %.1f, matrix computes %.1f\n", d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
                        RLOG("  vehicle parts ms a frame: light %.2f (refills %.2f, boxes %.2f), matrix %.2f, desc %.2f, "
                             "draw vcall %.2f, flush vcall %.2f\n", t[0], t[1], t[2], t[3], t[4], t[5], t[6]);
                    }
                }
                {   static uint64_t tus[512], rus[512], vus[512], cus[512]; static uint32_t tn[512], rn[512], vn[512], cn[512];
                    vt_report("tick", dpl_tick_split_vt, &dpl_tick_split_vt_lost, tus, tn, fr);
                    vt_report("render", dpl_render_split_vt, &dpl_render_split_vt_lost, rus, rn, fr);
                    vt_report("vehicles", dpl_veh_split_vt, &dpl_veh_split_vt_lost, vus, vn, fr);
                    vt_report("records", dpl_rec_split_vt, &dpl_rec_split_vt_lost, cus, cn, fr);
                    static uint64_t mus[512]; static uint32_t mn[512];
                    split_report(SPLIT_ARGS(tmat_222b90), fr); split_report(SPLIT_ARGS(tmat_202300), fr); split_report(SPLIT_ARGS(tmat_1fe6c0), fr); split_report(SPLIT_ARGS(tmat_4dd40), fr); split_report(SPLIT_ARGS(tmat_1aa2d0), fr);
                    vt_report("entities", dpl_mat_split_vt, &dpl_mat_split_vt_lost, mus, mn, fr);
                    if (g_vtdump) { g_vtdump = 0; vt_dump_file(); } }
                /* the vehicle update and the record building (decomp section 21; own = total - the listed calls) */
                split_report(SPLIT_ARGS(tveh_18aa00), fr); split_report(SPLIT_ARGS(tveh_189b50), fr);
                split_report(SPLIT_ARGS(tveh_18a710), fr); split_report(SPLIT_ARGS(tveh_136710), fr);
                split_report(SPLIT_ARGS(tveh_18a1c0), fr);
                /* M6 (11-16): the view traversal under 0xBE6A0 (slot 3 of the render frame's 16 slots): its call sites, the
                 * targets of its indirect ones (0x1C9DB0 [edi+0Ch] is the game update 0x135000), the FX list's 28 and the sky's 7 */
                split_report(SPLIT_ARGS(s3_be6a0), fr); split_report(SPLIT_ARGS(s3_1c9c80), fr); split_report(SPLIT_ARGS(s3_1c9d50), fr);
                split_report(SPLIT_ARGS(fxlist), fr); split_report(SPLIT_ARGS(sky), fr);
                { static uint64_t s3us[512]; static uint32_t s3n[512]; vt_report("slot 3", dpl_slot3_split_vt, &dpl_slot3_split_vt_lost, s3us, s3n, fr); }
                split_report(SPLIT_ARGS(trec_25f630), fr); split_report(SPLIT_ARGS(trec_25d8e0), fr); split_report(SPLIT_ARGS(trec_25e570), fr);
                split_report(SPLIT_ARGS(trec_25e500), fr); split_report(SPLIT_ARGS(trec_25e3e0), fr);
                split_report(SPLIT_ARGS(tparams), fr); split_report(SPLIT_ARGS(tparams2), fr);   /* 0x257B3F / 0x257BF7 setters */
                split_report(SPLIT_ARGS(tcull_250f80), fr); split_report(SPLIT_ARGS(tcull_251130), fr); split_report(SPLIT_ARGS(tcull_par), fr);
                split_report(SPLIT_ARGS(tradd_260060), fr); split_report(SPLIT_ARGS(tradd_25f630), fr); split_report(SPLIT_ARGS(tradd_25f400), fr);
                split_report(SPLIT_ARGS(tradd_25d8e0), fr); split_report(SPLIT_ARGS(tradd_25e670), fr); split_report(SPLIT_ARGS(tradd_25e570), fr);
                split_report(SPLIT_ARGS(tradd_25e500), fr); split_report(SPLIT_ARGS(tradd_269ee0), fr); split_report(SPLIT_ARGS(tradd_25e3e0), fr);
                split_report(SPLIT_ARGS(tradd_25ce70), fr);
                if (g_split_fd >= 0) { sceIoClose(g_split_fd); g_split_fd = -1; RLOG("splitdump: ux0:data/DPLVita/splitdump.txt written (frame %u)\n", g_frame); }
                {   /* the batch cull on the worker pool (decomp section 18; dpl_par.c): the game thread's counters, as deltas */
                    extern uint32_t dpl_cull_par_batches __attribute__((weak)), dpl_cull_par_reruns __attribute__((weak)),
                                    dpl_cull_par_depth __attribute__((weak));
                    extern int dpl_par_enabled __attribute__((weak));
                    static uint32_t last_b, last_r;
                    if (&dpl_cull_par_batches) {
                        uint32_t b = dpl_cull_par_batches, r = dpl_cull_par_reruns;
                        RLOG("  cull par: %.1f batches a frame in parallel, %u parts re-run serially (total %u), window depth 0x%X, pool %s\n",
                             (b - last_b) / fr, r - last_r, r, dpl_cull_par_depth, &dpl_par_enabled && dpl_par_enabled ? "on" : "off (par=0)");
                        last_b = b; last_r = r;
                    }
                }
                {   /* the menu's spawned cars hold their models in memory while they live (dev tools, dpl_spawn_hle.c, r243) */
                    extern uint32_t dpl_spawn_holds __attribute__((weak)), dpl_spawn_hold_adds __attribute__((weak)),
                                    dpl_spawn_hold_drops __attribute__((weak));
                    if (&dpl_spawn_hold_adds && dpl_spawn_hold_adds)
                        RLOG("  spawned cars: %u models held (%u holds made, %u dropped so far)\n", dpl_spawn_holds,
                             dpl_spawn_hold_adds, &dpl_spawn_hold_drops ? dpl_spawn_hold_drops : 0u);
                }
                {   /* CULL NATIVE (recchain 11, dpl_cull_hle.c): the batch loops as plain C per instance */
                    extern uint32_t dpl_cull_native __attribute__((weak)), dpl_cull_native_batches __attribute__((weak)),
                                    dpl_cull_native_replays __attribute__((weak));
                    static uint32_t last_nb, last_nr;
                    if (&dpl_cull_native && dpl_cull_native) {
                        const uint32_t b = dpl_cull_native_batches, r = dpl_cull_native_replays;
                        RLOG("  cull native: %.1f batches a frame, %.1f instances replayed for the dead stack a frame\n",
                             (b - last_nb) / fr, (r - last_nr) / fr);
                        last_nb = b; last_nr = r;
                    }
                }
            }
            memset(g_tp, 0, sizeof g_tp); g_frame_us = g_present_us = 0;
            g_frame_worst_us = g_frames_over150 = g_frames_over300 = 0;
            g_pt_total = g_pt_free = g_pt_misc = 0; g_vh_bytes = g_vh_us = g_rp_us = 0; g_vh_n = g_vs_n = g_vs_us = 0;
            g_rt_busy_us = g_rt_wait_us = g_rt_frame_wait_us = 0;
        }
        g_stats_t0 = now; frames = 0; g_stats_draws = g_stats_skipped = g_stats_tris = 0; g_stats_us = 0;
    }
    g_pt_total += sceKernelGetProcessTimeWide() - pt0;
}

static void dpl_render_thread_init(void)
{
    if (!g_on) return;
    glGenBuffers(4, g_vbo);
    glGenBuffers(1, &g_ibo);
    glGenBuffers(16, g_vbo_attr);
    glGenTextures(TEX_NAMES, g_tex_names);
    masked_clear_init();
    static const uint8_t black[4] = { 0, 0, 0, 0 };
    glGenTextures(1, &g_tex_fallback);
    glBindTexture(GL_TEXTURE_2D, g_tex_fallback);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, black);
    {   /* the black cube map: six 32x32 RGBA faces (faces of a GXM cube need their size, not a 1x1). r353: the GPU
         * steps between faces by the mip chain rounded up to 4 KB (exec_tex), 8 KB here, not the 4 KB face: the
         * last faces read past a 24 KB block (device 10-29: CAR REFLECTIONS off showed a checkerboard) */
        void *mem = gpu_alloc(6 * 8192);
        if (mem) {
            memset(mem, 0, 6 * 8192);
            glGenTextures(1, &g_cube_fallback);
            glBindTexture(GL_TEXTURE_CUBE_MAP, g_cube_fallback);
            int err = sceGxmTextureInitCube(vglGetGxmTexture(GL_TEXTURE_CUBE_MAP), mem, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 32, 32, 1);
            if (err < 0) RLOG("cube fallback init failed 0x%08X\n", err);
        }
    }
}
