/* dpl_settings.c - SPECIAL CONFIGURATIONS, the screen before the game boots (r321..r327, the user's requests 2026-10-26).
 *
 * Opened by the LiveArea's SPECIAL CONFIGURATIONS button (a liveitem with the target psla:-settings) or by holding
 * L + R while the game starts. It runs once the renderer is up and before the game image is loaded, and keeps the
 * settings the game reads at boot:
 *   ux0:data/DPLVita/env.txt      WORKER THREADS (DPL_PAR), VM PROFILER (DPL_VMPROF)
 *   ux0:data/DPLVita/options.txt  WEATHER, MUSIC, VIDEOS, DIALOGUE, IN-GAME MENU (the in-game menu's rows "rain", "music", "videos", "dialog",
 *                                 "menuaccess" + "menulevel")
 * port (12-24, the user): the rows for DPL_WIDESCREEN, DPL_ASPECT and DPL_LETTERBOX are gone; lines a user has in env.txt still act.
 * Other lines of both files are kept as they are. CROSS saves and starts the game (restarting the app when a boot
 * setting changed, so it takes effect now); CIRCLE starts the game without saving; SQUARE opens the MEDIA PLAYER.
 *
 * r327: drawn with the renderer's UI call (gxm14's dpl_render_ui_show: filled / outlined rects and text), the text in
 * the game's own menu font when its files are in ux0:data/DPLVita/font/ (proto_media.py font: font_page0/1.rgba,
 * font_glyphs.tsv, font_kerning.tsv), else in the port's 8 px font at the same layout. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/ctrl.h>
#include <psp2/appmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include "dpl_log.h"
#include "dpl_menu.h"
#include <psp2/io/stat.h>
#include "dpl_safefile.h"   /* ideas_1129 SAFE SAVE: env.txt / options.txt / the shader stamp written whole or not at all */
#include "gxm/xgl_seen.h"   /* R457: COMPILE SHADERS, the GPU layer's seen list (dpl/gxm/xgl_prog.c) */
#include "dpl_first.h"      /* port (12-26): the first start: loading screen, known shaders */
#if __has_include("dpl_build_tag.h")
#include "dpl_build_tag.h"   /* the revision (the build script writes it): part of COMPILE SHADERS AT BOOT's eboot stamp */
#else
#define DPL_BUILD_TAG "R?"
#endif

#define ENV_FILE "ux0:data/DPLVita/env.txt"
#define OPT_FILE "ux0:data/DPLVita/options.txt"
#define MP_ROOT  "ux0:data/DPLVita/"

typedef struct { const char *name, *help, *file, *key; const char *labels[4]; const char *values[4]; int n, dflt, v, was; int (*show)(void); } srow;
extern int dpl_dialog_have(void);                 /* port (12-24): dpl_wma_hle.c, the prototype's spoken lines are there */
static srow g_rows[] = {
    { "Weather (Vita exclusive)", "Ours, not in the original game. The first time it is on, the game compiles its shaders.", OPT_FILE, "rain",
      { "GAME", "SNOW (CHRISTMAS)", "RAIN" }, { "0", "2", "1" }, 3, 0, 0, 0 },
    { "Movie light (Vita exclusive)", "Sun, sky and colours as in the game's movies, by day; also with rain and snow.", OPT_FILE, "movielight",
      { "OFF", "ON" }, { "0", "1" }, 2, 0, 0, 0 },
    { "Music", "PROTOTYPE: its recordings. RETAIL + PROTO: retail's songs plus the prototype's cut ones.", OPT_FILE, "music",
      { "RETAIL", "PROTOTYPE", "RETAIL + PROTO" }, { "0", "1", "2" }, 3, 0, 0, 0 },
    { "Videos", "PROTOTYPE: the prototype's cutscenes (the credits stay retail's).", OPT_FILE, "videos",
      { "RETAIL", "PROTOTYPE" }, { "0", "1" }, 2, 0, 0, 0 },
    { "Dialogue", "PROTOTYPE: its own recordings of 22 spoken lines; the other lines stay retail's.", OPT_FILE, "dialog",
      { "RETAIL", "PROTOTYPE" }, { "0", "1" }, 2, 0, 0, 0, dpl_dialog_have },
    { "In-game menu", "ESSENTIAL: without the NATIVE, DEBUG and DEV pages. OFF: the menu does not open in the game.", OPT_FILE, "menuaccess",
      { "OFF", "ESSENTIAL", "FULL" }, { "2", "0", "0" }, 3, 2, 0, 0 },   /* two keys: row_read / row_write */
    { "Worker threads", "KEEP IT ON. OFF is a test: everything on one core, the game runs much slower.", ENV_FILE, "DPL_PAR",
      { "ON", "OFF" }, { NULL, "0" }, 2, 0, 0, 0 },
    { "VM profiler", "ON: the sampling profiler can be used (developer).", ENV_FILE, "DPL_VMPROF",
      { "OFF", "ON" }, { NULL, "1" }, 2, 0, 0, 0 },
};
enum { NROWS = sizeof g_rows / sizeof g_rows[0] };
/* R457: COMPILE SHADERS, one item below the rows (an action: no file, no value to save). The pitch shrinks with the
 * items so the help line stays above the controls line (8 rows at 48 px had already put it under the footer: 502 > 508 - 46) */
static int g_vis[NROWS], g_nvis;                  /* port (12-24): the rows shown (DIALOGUE only with its files) */
#define I_COMPILE g_nvis
#define NITEMS (g_nvis + 1)
#define ROWP (342 / NITEMS < 48 ? 342 / NITEMS : 48)

/* ---- the two key=value files ---- */
static char g_env[8192], g_opt[16384];
static int read_file(const char *path, char *buf, unsigned cap)
{   /* ideas_1129 SAFE SAVE: <name> (0 bytes too); unreadable: <name>.bak; missing: <name>.tmp (dpl_safefile.h). 0 = no file, as fopen's NULL was */
    return dpl_safe_read(path, buf, cap, NULL, NULL) >= 0;
}
/* the value of key in buf (a static copy), NULL when there is no such line */
static const char *get_key(const char *buf, const char *key)
{
    static char val[64];
    const size_t kl = strlen(key);
    for (const char *p = buf; *p; ) {
        const char *e = strpbrk(p, "\r\n");
        const size_t ll = e ? (size_t)(e - p) : strlen(p);
        if (ll > kl && !strncmp(p, key, kl) && p[kl] == '=') {
            size_t vl = ll - kl - 1; if (vl >= sizeof val) vl = sizeof val - 1;
            memcpy(val, p + kl + 1, vl); val[vl] = 0;
            return val;
        }
        if (!e) break;
        p = e + 1; while (*p == '\r' || *p == '\n') ++p;
    }
    return NULL;
}
/* buf with key's line replaced by key=value, or removed (value NULL), or appended */
static void set_key(char *buf, unsigned cap, const char *key, const char *value)
{
    static char out[16384];
    unsigned o = 0; int done = 0;
    const size_t kl = strlen(key);
    for (const char *p = buf; *p; ) {
        const char *e = strpbrk(p, "\r\n");
        const size_t ll = e ? (size_t)(e - p) : strlen(p);
        const int mine = ll > kl && !strncmp(p, key, kl) && p[kl] == '=';
        if (mine) {
            if (value && !done) o += (unsigned)snprintf(out + o, sizeof out - o, "%s=%s\n", key, value);
            done = 1;
        } else if (ll && o + ll + 2 < sizeof out) { memcpy(out + o, p, ll); o += (unsigned)ll; out[o++] = '\n'; }
        if (!e) break;
        p = e + 1; while (*p == '\r' || *p == '\n') ++p;
    }
    if (!done && value) o += (unsigned)snprintf(out + o, sizeof out - o, "%s=%s\n", key, value);
    out[o < sizeof out ? o : sizeof out - 1] = 0;
    snprintf(buf, cap, "%s", out);
}
/* port (12-24): a row's value from its file, and into it. In-game menu has two keys: menuaccess (2 = OFF; 0 and 1, buttons + corner tap / buttons only, are the
 * in-game row OPEN THIS MENU's and stay as they are) and menulevel (1 = ESSENTIAL) */
static int row_is_menu(const srow *r) { return !strcmp(r->key, "menuaccess"); }
static void movie_moved(void)                     /* port (12-26): R493 / R494 saved MOVIE LIGHT as WEATHER = 3 (dpl_menu.c's options_load does the same) */
{
    const char *v = get_key(g_opt, "rain");
    if (v && !strcmp(v, "3")) { set_key(g_opt, sizeof g_opt, "rain", "0"); set_key(g_opt, sizeof g_opt, "movielight", "1"); }
}
static void row_read(srow *r)
{
    movie_moved();
    const char *v = get_key(!strcmp(r->file, ENV_FILE) ? g_env : g_opt, r->key);
    r->v = r->dflt;
    if (row_is_menu(r)) {
        const int off = v && !strcmp(v, "2");
        const char *l = get_key(g_opt, "menulevel");
        r->v = off ? 0 : l && !strcmp(l, "1") ? 1 : 2;
    } else for (int k = 0; k < r->n; ++k) if (v && r->values[k] && !strcmp(v, r->values[k])) r->v = k;
    r->was = r->v;
}
static void row_write(const srow *r)
{
    const int env = !strcmp(r->file, ENV_FILE);
    if (row_is_menu(r)) {
        if (!r->v || !r->was) set_key(g_opt, sizeof g_opt, "menuaccess", r->values[r->v]);
        if (r->v) set_key(g_opt, sizeof g_opt, "menulevel", r->v == 1 ? "1" : "0");
    } else set_key(env ? g_env : g_opt, env ? sizeof g_env : sizeof g_opt, r->key, r->values[r->v]);
}
static int write_file(const char *path, const char *buf)
{   /* ideas_1129 SAFE SAVE: whole or not at all (dpl_safefile.h: a failure is a [fail] line and keeps the old file; an all-default env.txt is 0 bytes) */
    return dpl_safe_write(path, buf, (unsigned)strlen(buf));
}

/* ---- the UI: rects and text in the game's font (or the port's), built per frame, shown by dpl_render_ui_show ---- */
enum {
    C_BG = 0x0B0B0FFFu, C_HEAD = 0x6E0C18FFu, C_HEAD2 = 0xC8102EFFu, C_PANEL = 0x17171DE8u, C_ROW = 0x22222AE0u,
    C_SEL = 0xC8102EC0u, C_SELEDGE = 0xFF4A5EFFu, C_WHITE = 0xFFFFFFFFu, C_DIM = 0x9A9CA6FFu, C_ACCENT = 0xFFD54FFFu,
    C_GREEN = 0x66DD88FFu, C_BLUE = 0x3D8BFFFFu, C_ORANGE = 0xFF9A1FFFu, C_BAR = 0x2C2C36FFu, C_SHADE = 0x000000A0u,
};
static dpl_ui_item g_ui[200];
static char g_uitxt[200][96];
static unsigned g_un;
static int g_font_ok;                             /* the game's font is loaded */
static void ui_begin(void) { g_un = 0; }
static void ui_rect(int x, int y, int w, int h, uint32_t rgba)
{
    if (g_un >= sizeof g_ui / sizeof g_ui[0]) return;
    dpl_ui_item *u = &g_ui[g_un++];
    memset(u, 0, sizeof *u);
    u->kind = 0; u->x = (int16_t)x; u->y = (int16_t)y; u->w = (int16_t)w; u->h = (int16_t)h; u->rgba = rgba;
}
static void ui_frame(int x, int y, int w, int h, uint32_t rgba, float lw)
{
    if (g_un >= sizeof g_ui / sizeof g_ui[0]) return;
    dpl_ui_item *u = &g_ui[g_un++];
    memset(u, 0, sizeof *u);
    u->kind = 1; u->x = (int16_t)x; u->y = (int16_t)y; u->w = (int16_t)w; u->h = (int16_t)h; u->rgba = rgba; u->scale = lw;
}
/* text of about px pixels a line: the game's font at px / 28, else the port's 8 px font at the nearest whole scale */
static float ui_scale(int px, int *font) { *font = g_font_ok; return g_font_ok ? (float)px / 28.0f : (float)(px >= 12 ? px / 8 : 1); }
static int ui_width(const char *s, int px) { int f; const float sc = ui_scale(px, &f); return dpl_render_text_width(s, f, sc); }
static void ui_text(int x, int y, int px, uint32_t rgba, const char *s)
{
    if (g_un >= sizeof g_ui / sizeof g_ui[0]) return;
    const unsigned k = g_un;
    dpl_ui_item *u = &g_ui[g_un++];
    memset(u, 0, sizeof *u);
    int f; u->scale = ui_scale(px, &f); u->font = (uint8_t)f;
    u->kind = 2; u->x = (int16_t)x; u->y = (int16_t)y; u->rgba = rgba;
    snprintf(g_uitxt[k], sizeof g_uitxt[k], "%s", s);
    if (!g_font_ok) for (char *p = g_uitxt[k]; (p = strchr(p, '&')) != NULL; ) *p = '+';   /* the port's font has no & */
    u->text = g_uitxt[k];
}
static void ui_text_right(int xr, int y, int px, uint32_t rgba, const char *s) { ui_text(xr - ui_width(s, px), y, px, rgba, s); }
static void ui_text_center(int xc, int y, int px, uint32_t rgba, const char *s) { ui_text(xc - ui_width(s, px) / 2, y, px, rgba, s); }
/* a small coloured tag (RETAIL ONLY ...) ending at xr; returns its left edge */
static int ui_badge(int xr, int y, uint32_t rgba, const char *s)
{
    const int w = ui_width(s, 14) + 14;
    ui_rect(xr - w, y, w, 20, rgba);
    ui_text(xr - w + 7, y + 3, 14, C_WHITE, s);
    return xr - w;
}
static void ui_header(const char *title, const char *right)
{
    ui_rect(0, 0, 960, 544, C_BG);
    ui_rect(0, 0, 960, 66, C_HEAD);
    ui_rect(0, 62, 960, 4, C_HEAD2);
    ui_text(32, 16, 34, C_WHITE, title);
    if (right && 32 + ui_width(title, 34) + 20 <= 928 - ui_width(right, 16)) ui_text_right(928, 26, 16, 0xFFFFFFB0u, right);   /* port (12-24): not over the title (the port's font) */
}
/* port (12-24, the user): a button name as our own button pictures (the ones the game shows), its middle at height ym; returns the width. draw 0: only measured */
static int ui_button(int x, int ym, const char *name, int draw)
{
    static const struct { const char *name; int8_t icon[2]; } k[] = {
        { "CROSS", { DPL_UII_CROSS, -1 } }, { "CIRCLE", { DPL_UII_CIRCLE, -1 } }, { "SQUARE", { DPL_UII_SQUARE, -1 } }, { "TRIANGLE", { DPL_UII_TRIANGLE, -1 } },
        { "SELECT", { DPL_UII_SELECT, -1 } }, { "START", { DPL_UII_START, -1 } }, { "L/R", { DPL_UII_L, DPL_UII_R } }, { "LEFT/RIGHT", { DPL_UII_PAD_LR, -1 } },
        { "UP/DOWN", { DPL_UII_PAD_UD, -1 } } };
    int x0 = x;
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; ++i) {
        if (strcmp(k[i].name, name)) continue;
        for (int j = 0; j < 2 && k[i].icon[j] >= 0; ++j) {
            int w = 0, h = 0;
            dpl_render_ui_icon_size(k[i].icon[j], &w, &h);
            if (j) x += 3;
            if (draw && g_un < sizeof g_ui / sizeof g_ui[0]) {
                dpl_ui_item *u = &g_ui[g_un++];
                memset(u, 0, sizeof *u);
                u->kind = 3; u->x = (int16_t)x; u->y = (int16_t)(ym - h / 2); u->w = k[i].icon[j];
            }
            x += w;
        }
        return x - x0;
    }
    const int bw = ui_width(name, 14) + 12;           /* no picture: the name in a box */
    if (draw) { ui_rect(x, ym - 10, bw, 20, 0x3A3A46FFu); ui_text(x + 6, ym - 7, 14, C_ACCENT, name); }
    return bw;
}
/* pairs of a button name and what it does, from x on; returns the width (without the last gap) */
static int ui_keys_px = 16;                       /* the words' size (ui_footer: smaller in the port's font when the line is too long) */
static int ui_keys(int x, int ym, const char *const *pairs, int n, int draw)
{
    const int x0 = x;
    for (int i = 0; i + 1 < n; i += 2) {
        if (i) x += 22;
        x += ui_button(x, ym, pairs[i], draw) + 8;
        if (draw) ui_text(x, ym - ui_keys_px / 2, ui_keys_px, C_DIM, pairs[i + 1]);
        x += ui_width(pairs[i + 1], ui_keys_px);
    }
    return x - x0;
}
/* the controls line at the bottom */
static void ui_footer(const char *const *pairs, int n)
{
    ui_rect(0, 508, 960, 36, 0x101014FFu);
    ui_rect(0, 508, 960, 2, 0x2A2A34FFu);
    if (ui_keys(0, 0, pairs, n, 0) > 896) ui_keys_px = 9;
    ui_keys(32, 527, pairs, n, 1);
    ui_keys_px = 16;
}
static void ui_show(void) { dpl_render_ui_show(g_ui, g_un, NULL, 0, 0, 0); }

/* ---- THE LOADING SCREEN (port, 12-26; players' wish, passed on by the user: "a loading screen with a progress bar when booting would be good",
 * "for compiling shaders at boot for the first time"): the start-up picture, darker, with a bar at the bottom right; from the renderer's start to
 * the game's first own frame. The picture is dpl_first_data.c's (640 x 480, 256 colours), made YUY2 once and given back by dpl_loading_end. */
static struct { uint8_t *yuy2; int tried, percent; } g_ld;
static uint8_t ld_y(const uint8_t *c) { return (uint8_t)(16 + ((66 * c[0] + 129 * c[1] + 25 * c[2] + 128) >> 8)); }   /* BT.601 video range, as pic_draw reads it */
static void ld_picture(void)
{
    if (g_ld.tried) return;
    g_ld.tried = 1;
    enum { W = DPL_FIRST_PIC_W, H = DPL_FIRST_PIC_H };
    if (!(g_ld.yuy2 = (uint8_t *)malloc(W * H * 2))) { dpl_logf("[settings] [fail] loading screen: no %d KB for its picture\n", W * H * 2 / 1024); return; }
    uint8_t *o = g_ld.yuy2;
    for (unsigned i = 0; i < W * H; i += 2, o += 4) {
        const uint8_t *a = dpl_first_pal + 3u * dpl_first_pic[i], *b = dpl_first_pal + 3u * dpl_first_pic[i + 1];
        const int r = a[0] + b[0], g = a[1] + b[1], u = a[2] + b[2];
        o[0] = ld_y(a); o[2] = ld_y(b);
        o[1] = (uint8_t)(128 + ((-38 * r - 74 * g + 112 * u + 256) >> 9)); o[3] = (uint8_t)(128 + ((112 * r - 94 * g - 18 * u + 256) >> 9));
    }
}
enum { LD_X = 500, LD_W = 436, LD_Y = 396 };
/* title over the bar, percent at its right end; line: what is happening; skip: the CIRCLE line */
static void ld_draw(int percent, const char *title, const char *line, int skip)
{
    char s[16];
    percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
    ld_picture();
    ui_begin();
    if (!g_ld.yuy2) ui_rect(0, 0, 960, 544, C_BG);
    ui_text(LD_X, LD_Y, 22, C_WHITE, title);
    snprintf(s, sizeof s, "%d%%", percent);
    ui_text_right(LD_X + LD_W, LD_Y, 22, C_WHITE, s);
    ui_rect(LD_X, LD_Y + 30, LD_W, 10, C_BAR);
    if (percent) ui_rect(LD_X, LD_Y + 30, LD_W * percent / 100, 10, C_HEAD2);
    const int px = g_font_ok ? 16 : 9;               /* the port's font: 8 px a char, 54 in the bar's width */
    if (line) ui_text(LD_X, LD_Y + 50, px, 0xD0D0D8FFu, line);
    if (skip) {
        static const char *const k[] = { "CIRCLE", "Skip: made while you play instead" };
        ui_keys_px = px; ui_keys(LD_X, LD_Y + 82, k, 2, 1); ui_keys_px = 16;
    }
    dpl_render_ui_show(g_ui, g_un, g_ld.yuy2, DPL_FIRST_PIC_W, DPL_FIRST_PIC_H, DPL_FIRST_PIC_W * 2);
}
void dpl_loading(int percent) { g_ld.percent = percent; ld_draw(percent, "LOADING", NULL, 0); }
void dpl_loading_end(void) { free(g_ld.yuy2); g_ld.yuy2 = NULL; g_ld.tried = 0; }

/* ---- R457 (port, 11-22): COMPILE SHADERS (research/r457_prep_1122/GPU_INTERFACE_1122.txt; the GPU's API
 * research/gpu_seen_1122, dpl/gxm/xgl_seen.h). The render records each new program's key (program_for -> xgl_seen_add);
 * this compiles, on the boot thread, every recorded program's two shaders through THIS eboot's translator into the shader
 * cache, before the game starts (xgl_seen_compile: pack and cache hits skipped, one shader at a time, 0.2-0.4 s each).
 * The in-game compiles of the same eboot land in the same cache, so a pass is needed once per NEW eboot (its translator
 * or shader generator may give other texts, so every known key may miss): COMPILE SHADERS AT BOOT (the in-game menu's PORT
 * page, key shaderboot, default ON since 12-26) runs it at the first start of an eboot whose stamp (DPL_BUILD_TAG, app0:eboot.bin's
 * size and time) is not in the shader folder's shaderboot.txt; a complete pass (here or at boot) writes the stamp; a
 * cancelled one does not (the next start goes on: what was compiled is a cache hit then). CIRCLE stops between shaders. */
extern int prog_texts_cb(const void *key32, char **vtext, char **ftext);   /* the render: prog_texts(key, .., NULL) */
int dpl_shader_bootcompile = 1;   /* the menu's COMPILE SHADERS AT BOOT (initializer = its default 1); set from options.txt here */
#define SHB_KEY   "shaderboot"
/* port (12-26, the user on R490): the stamp lies in the folder of the shaders it speaks of (ux0:data/shader_cache/<title>/v2, made at every start by the
 * GPU layer), so a player who deletes that folder gets the loading screen again. In ux0:data/DPLVita it outlived them and the game made them silently */
extern char g_xgl_cache_dir[96];   /* dpl/gxm/xgl_core.c */
static const char *shb_stamp(void) { static char p[128]; snprintf(p, sizeof p, "%s/shaderboot.txt", g_xgl_cache_dir); return p; }
#define SHB_STAMP shb_stamp()
static const char k_compile_help[] = "CROSS compiles the shaders of every program the game has used (CIRCLE stops)";
static const char k_compile_help8[] = "CROSS COMPILES ALL KNOWN SHADERS, CIRCLE STOPS";
/* The port's 8 px font (the boot pass: the game's font is loaded only for the screen; or its files are missing): a char is
 * 8 x (px / 8) px wide, so it gets short lines, each proved by chk_bootfont.py (x + the widest form <= 960): the counts in
 * them are clamped to 4 digits (SEEN_CAP 4096 keys, 8192 shaders), the seconds to 5. On screen: no '[' / ']' (the font). */
#define CC4(v) ((v) < 0 ? 0 : (v) > 9999 ? 9999 : (v))
#define CCU(v, m) ((v) > (m) ? (m) : (v))
typedef struct {
    const char *title; uint64_t t0, drawn, pad_t0; int done, total, compiled, cancelled;
    unsigned failed, unres;                       /* xgl_seen_last's (rev 3) */
    int boot;                                     /* port (12-26): the boot pass: on the loading screen */
} cc_t;
static cc_t g_cc;                                 /* the last pass (its screen, its result) */
static char g_cc8[64];                            /* the port's font: the result's second line (the counts), or "" */
static SceCtrlData g_ccpad[64];
/* CIRCLE in any of the pad's last 64 samples (~1 s) newer than the start: a tap while a shader compiles is not missed */
static int cc_cancel(void *u)
{
    cc_t *c = (cc_t *)u;
    if (c->cancelled) return 1;
    const int n = sceCtrlPeekBufferPositive(0, g_ccpad, 64);
    for (int i = 0; i < n; ++i)
        if (g_ccpad[i].timeStamp > c->pad_t0 && (g_ccpad[i].buttons & SCE_CTRL_CIRCLE)) c->cancelled = 1;
    if (c->cancelled) dpl_logf("[settings] %s: CIRCLE - stopping after %d of %d programs\n", c->title, c->done, c->total);
    return c->cancelled;
}
/* the pass's lines in the port's font (see CC4): short forms, each one proved to fit by chk_bootfont.py */
static void cc_draw8(const cc_t *c, unsigned el, unsigned left, const char *result, uint32_t rc)
{
    char s[64];
    if (result) ui_text(56, 150, 22, rc, result);
    else if (c->done > 0 && c->done < c->total) {
        snprintf(s, sizeof s, "COMPILING %d OF %d, %u S LEFT", CC4(c->done + 1), CC4(c->total), CCU(left, 99999u));
        ui_text(56, 150, 26, C_WHITE, s);
    } else {
        snprintf(s, sizeof s, "COMPILING %d OF %d", CC4(c->done < c->total ? c->done + 1 : c->total), CC4(c->total));
        ui_text(56, 150, 26, C_WHITE, s);
    }
    snprintf(s, sizeof s, "%d OF %d DONE, %d COMPILED, %u S", CC4(c->done), CC4(c->total), CC4(c->compiled),
             CCU(el, 99999u));
    ui_text(56, 230, 18, C_DIM, s);
    if (!result) {
        ui_text(56, 262, 18, C_DIM, "INTO THE SHADER CACHE OF THIS EBOOT");
        ui_text(56, 290, 18, C_DIM, c->cancelled ? "STOPPING AFTER THIS SHADER" : "COMPILED ONES ARE SKIPPED");
    } else if (g_cc8[0]) ui_text(48, 262, 18, rc, g_cc8);   /* COMPILED N, FAILED F, NOT COMPILABLE AT BOOT U */
}
/* port (12-26): the boot pass on the loading screen. All shaders there already (an update that changed none, about 2 s): just LOADING */
enum { LD_FONT = 45, LD_SHADERS = 95 };             /* the bar, percent: the font done, the shaders done */
static void cc_boot_draw(const cc_t *c, uint64_t now)
{
    if (!c->compiled) { ld_draw(LD_FONT + (c->total > 0 ? (LD_SHADERS - LD_FONT) * c->done / c->total : 0), "LOADING", NULL, 0); return; }
    char s[96];
    const uint64_t el = now - c->t0;
    const unsigned secs = c->done > 0 ? (unsigned)(el / (uint64_t)c->done * (uint64_t)(c->total - c->done) / 1000000u) : 0;
    if (c->cancelled) snprintf(s, sizeof s, "Stopping after this one");
    else if (c->done < 8 || el < 5000000u) snprintf(s, sizeof s, "Only at the first start. %d of %d", c->done, c->total);
    else if (secs >= 90u) snprintf(s, sizeof s, "Only at the first start. %d of %d, about %u min left", c->done, c->total, CCU((secs + 30u) / 60u, 99u));
    else snprintf(s, sizeof s, "Only at the first start. %d of %d, about %u s left", c->done, c->total, (secs + 4u) / 5u * 5u);
    ld_draw(c->total > 0 ? (int)(100LL * c->done / c->total) : 0, "COMPILING SHADERS", s, !c->cancelled);
}
static void cc_draw(const cc_t *c, uint64_t now, const char *result, uint32_t rc)
{
    char s[96];
    if (c->boot) { if (!result) cc_boot_draw(c, now); return; }
    ui_begin();
    ui_header(c->title, "DRIVER: PARALLEL LINES");
    ui_rect(32, 120, 896, 230, C_PANEL);
    const unsigned el = (unsigned)((now - c->t0) / 1000000u);
    unsigned secs = 0;
    if (c->done > 0 && c->done < c->total) {         /* the running mean per key so far, times the keys left */
        const uint64_t left = (now - c->t0) / (uint64_t)c->done * (uint64_t)(c->total - c->done);
        secs = (unsigned)((left + 999999u) / 1000000u);
    }
    if (!g_font_ok) cc_draw8(c, el, secs, result, rc);
    else {
        if (result) ui_text(56, 150, 22, rc, result);
        else if (c->done > 0 && c->done < c->total) {
            snprintf(s, sizeof s, "COMPILING %d OF %d, ABOUT %u S LEFT", c->done + 1, c->total, secs);
            ui_text(56, 150, 26, C_WHITE, s);
        } else {
            snprintf(s, sizeof s, "COMPILING %d OF %d", c->done < c->total ? c->done + 1 : c->total, c->total);
            ui_text(56, 150, 26, C_WHITE, s);
        }
        snprintf(s, sizeof s, "%d of %d programs done, %d shaders compiled, %u s", c->done, c->total, c->compiled, el);
        ui_text(56, 230, 18, C_DIM, s);
        if (!result) {
            ui_text(56, 262, 18, C_DIM, "Each program's shaders through this eboot's translator into the shader cache.");
            ui_text(56, 290, 18, C_DIM, c->cancelled ? "Stopping after this shader..." : "Already compiled ones are skipped.");
        }
    }
    ui_rect(56, 200, 848, 12, C_BAR);
    if (c->total > 0) ui_rect(56, 200, (int)((int64_t)848 * c->done / c->total), 12, C_HEAD2);
    static const char *const keys[] = { "CIRCLE", "Stop (the rest next time)" };
    ui_footer(keys, result ? 0 : 2);
    ui_show();
}
/* after each key (xgl_seen_compile, this thread): the screen at most every 100 ms - each ui_show waits for the display */
static void cc_progress(int done, int total, int compiled, void *u)
{
    cc_t *c = (cc_t *)u;
    c->done = done; c->total = total; c->compiled = compiled;
    const uint64_t now = sceKernelGetProcessTimeWide();
    if (done < total && now - c->drawn < (c->boot ? 250000u : 100000u)) return;
    if (c->boot) sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);   /* minutes without a button at a first start: the screen stays on */
    c->drawn = now;
    cc_draw(c, now, NULL, 0);
}
/* this eboot: its revision, app0:eboot.bin's size and modification time */
static void eboot_stamp(char *s, unsigned cap)
{
    SceIoStat st; memset(&st, 0, sizeof st);
    const int r = sceIoGetstat("app0:eboot.bin", &st);
    snprintf(s, cap, "%s %lld %04u%02u%02u-%02u%02u%02u", DPL_BUILD_TAG, r < 0 ? -1LL : (long long)st.st_size,
             (unsigned)st.st_mtime.year, (unsigned)st.st_mtime.month, (unsigned)st.st_mtime.day, (unsigned)st.st_mtime.hour,
             (unsigned)st.st_mtime.minute, (unsigned)st.st_mtime.second);
}
/* COMPILE SHADERS: 1 a complete pass, 2 complete but failed or not compilable at boot > 0 (the stamp written in both: the
 * same eboot gives the same texts, its next boot's pass would only repeat them; the game compiles what it can itself),
 * 0 cancelled, -1 no seen list. note = the result line with xgl_seen_last's counts ("compiled N, failed F, not compilable
 * at boot U"); in the port's font the note is the short status and the counts are g_cc8, its second line */
/* port (12-26): no shader compiler on this Vita (libshacccg.suprx, where vitaShaRK looks: dpl/gxm/xgl_core.c). The boot pass then stops at the
 * first shader that would have to be made, and the player is told; when none is missing the file is not needed */
static int g_cc_boot, g_cc_nocomp, g_cc_need;
static int no_compiler(void)
{
    SceIoStat st;
    return sceIoGetstat("ur0:data/libshacccg.suprx", &st) < 0 && sceIoGetstat("ur0:data/external/libshacccg.suprx", &st) < 0;
}
extern int xgl_shader_cached(int vertex, const char *src, unsigned len);   /* dpl/gxm/xgl_prog.c: in the eboot's pack or the cache */
static int boot_texts(const void *key32, char **v, char **f)
{
    const int r = prog_texts_cb(key32, v, f);
    if (g_cc_nocomp && r >= 0 && *v && *f && !(xgl_shader_cached(1, *v, (unsigned)strlen(*v)) && xgl_shader_cached(0, *f, (unsigned)strlen(*f)))) g_cc_need = 1;
    return r;
}
/* the compiler itself is broken: nothing made and many failed (about 90 at a first start). A few that can never be made are no reason to stop a player
 * (the Coordinator, ADD96 BA475: one such key and a new version, everything else there: the message came at every start) */
static int cc_broken(int made, int failed) { return !made && failed >= 8; }
static int boot_cancel(void *u) { if (g_cc_need) ((cc_t *)u)->cancelled = 1; return cc_cancel(u); }
static int compile_shaders(const char *title, char *note, unsigned cap)
{
    unsigned keys = 0, on_file = 0, dropped = 0;
    xgl_seen_stats(&keys, &on_file, &dropped);
    cc_t c; memset(&c, 0, sizeof c);
    c.title = title; c.total = (int)keys; c.t0 = sceKernelGetProcessTimeWide(); c.boot = g_cc_boot;
    const int np = sceCtrlPeekBufferPositive(0, g_ccpad, 64);   /* samples up to now are not a cancel */
    for (int i = 0; i < np; ++i) if (g_ccpad[i].timeStamp > c.pad_t0) c.pad_t0 = g_ccpad[i].timeStamp;
    dpl_logf("[settings] %s: %u programs known, %u on file, %u dropped (list full)\n", title, keys, on_file, dropped);
    cc_draw(&c, c.t0, NULL, 0);
    const int r = xgl_seen_compile(c.boot ? boot_texts : prog_texts_cb, cc_progress, c.boot ? boot_cancel : cc_cancel, &c);
    unsigned have = 0, comp = 0, failed = 0, unres = 0;      /* the pass's counts (the GPU's xgl_seen_last) */
    if (r >= 0) xgl_seen_last(&have, &comp, &failed, &unres);
    c.failed = failed; c.unres = unres;
    const unsigned secs = (unsigned)((sceKernelGetProcessTimeWide() - c.t0 + 500000u) / 1000000u);
    const int sh = !g_font_ok;                      /* the port's font: the short forms (chk_bootfont.py) */
    int ok = 1;
    g_cc8[0] = 0;
    if (r < 0) {
        snprintf(note, cap, "%s", sh ? "FAILED: NO PROGRAMS LIST THIS BOOT, SEE THE LOG"
                                     : "Failed: no programs list this boot (see the COMPILE SHADERS fail lines in the log)");
        dpl_logf("[settings] [fail] %s: xgl_seen_compile returned %d (no seen list: dpl_main's xgl_seen_load line)\n", title, r);
        ok = -1;
    } else if (c.cancelled && c.done < c.total) {
        snprintf(note, cap, sh ? "STOPPED AT %d OF %d, %u S, THE REST NEXT TIME" : "Cancelled at %d of %d, %u s",
                 CC4(c.done), CC4(c.total), CCU(secs, 99999u));
        ok = 0;
    } else if (!c.total) {
        snprintf(note, cap, "%s", sh ? "NO PROGRAMS KNOWN YET" : "No programs known yet: the game records them as it draws them");
    } else {
        snprintf(note, cap, sh ? "DONE: %d PROGRAMS, %u S" : "Done: %d programs, %u s", CC4(c.total), CCU(secs, 99999u));
        if (failed || unres) ok = 2;
    }
    if (r >= 0 && c.total) {                        /* the coordinator's line, after the status (game's font) / below it */
        char n3[64];
        snprintf(n3, sizeof n3, sh ? "COMPILED %u, FAILED %u, NOT COMPILABLE AT BOOT %u"
                                   : ": compiled %u, failed %u, not compilable at boot %u",
                 CCU(comp, 9999u), CCU(failed, 9999u), CCU(unres, 9999u));
        if (sh) memcpy(g_cc8, n3, sizeof g_cc8);
        else { const size_t n = strlen(note); if (n + 1 < cap) snprintf(note + n, cap - n, "%s", n3); }
        if (failed || unres)
            dpl_logf("[settings] [fail] %s: failed %u, not compilable at boot %u (keys not resolvable), compiled %u, already"
                     " there %u (xgl_seen_last, the GPU's COMPILE SHADERS lines above)\n", title, failed, unres, comp, have);
        else dpl_logf("[settings] %s: compiled %u, failed 0, not compilable at boot 0, already there %u\n", title, comp, have);
    }
    dpl_logf("[settings] %s: %s%s%s\n", title, note, g_cc8[0] ? " / " : "", g_cc8);
    g_cc = c;
    if (ok >= 1 && c.total && !cc_broken(comp, failed)) {   /* port (12-26): a broken compiler: tried again at the next start */
        char stamp[96];
        eboot_stamp(stamp, sizeof stamp);
        char line[112];
        snprintf(line, sizeof line, "%s\n", stamp);
        if (!write_file(SHB_STAMP, line)) dpl_logf("[settings] [fail] %s: %s not written\n", title, SHB_STAMP);
    }
    return ok;
}
/* port (12-26): a saved 0 / 1 row before the in-game menu exists. No line: the menu's default; a line that still holds the old default from before
 * the default moved (options.txt's optsver, dpl_menu.c's k_dflt_moves: this row's place there): the new one, as options_load does later this boot */
static int boot_row(const char *key, int dflt, int moved_at)
{
    const char *v = get_key(g_opt, key);
    if (!v) return dflt;
    const int on = atoi(v) != 0;
    if (on == dflt) return on;
    v = get_key(g_opt, "optsver");
    return (v ? atoi(v) : 0) < moved_at ? dflt : on;
}
enum { MOVED_VSREMAP = 39, MOVED_PSFAST = 41, MOVED_SHADERBOOT = 85 };   /* checked: research/port_firststart_1226/test/chk_moves.py */
static int ask(const char *title, const char *const *line, int n);       /* below: 1 CROSS (or START): close, 0 CIRCLE: go on */
/* COMPILE SHADERS AT BOOT (dpl_shader_bootcompile, from options.txt's shaderboot: the in-game menu loads its rows only once
 * the game runs): a pass at the first start of a new eboot, on the loading screen, CIRCLE stops it. A new Vita's list is the one that comes
 * with the port (dpl_first.c). 0: the player closes the game */
static int shaders_at_boot(void)
{
    read_file(OPT_FILE, g_opt, sizeof g_opt);       /* (dpl_settings_boot reads it again) */
    {   /* gxm92 PIXEL SHADERS FAST (GPU backend 12-21) and, port (12-26), VERTEX CONSTANTS PACKED: the rows before the boot pass, so COMPILE SHADERS keys
         * the set the game will draw with (dpl_render_vgl.c's prog_texts_cb, key bits 30, 29); the in-game menu writes the same later. Without a saved
         * line (a new player) both are ON since release 0.9: before 12-26 the pass took them as OFF and would have made shaders nobody uses */
        extern int dpl_ps_fastprec, dpl_vs_remap;
        dpl_ps_fastprec = boot_row("psfast", 1, MOVED_PSFAST);
        dpl_vs_remap = boot_row("vsremap", 1, MOVED_VSREMAP);
        dpl_logf("[settings] shader set of this start: PIXEL SHADERS FAST %d, VERTEX CONSTANTS PACKED %d\n", dpl_ps_fastprec, dpl_vs_remap);
    }
    dpl_shader_bootcompile = boot_row(SHB_KEY, 1, MOVED_SHADERBOOT);
    if (!dpl_shader_bootcompile) return 1;
    char now[96], was[112];
    eboot_stamp(now, sizeof now);
    read_file(SHB_STAMP, was, sizeof was);
    was[strcspn(was, "\r\n")] = 0;
    if (!strcmp(was, now)) { dpl_logf("[settings] COMPILE SHADERS AT BOOT: done for this eboot (%s)\n", now); return 1; }
    unsigned keys = 0, on_file = 0, dropped = 0;
    xgl_seen_stats(&keys, &on_file, &dropped);
    dpl_logf("[settings] COMPILE SHADERS AT BOOT: a new eboot (%s; the last pass: %s), %u programs known\n", now,
             was[0] ? was : "none", keys);
    if (!keys) return 1;
    char note[128];
    g_cc_boot = 1; g_cc_need = 0; g_cc_nocomp = no_compiler();
    if (g_cc_nocomp) dpl_logf("[settings] [fail] no shader compiler: neither ur0:data/libshacccg.suprx nor ur0:data/external/libshacccg.suprx\n");
    compile_shaders("COMPILE SHADERS AT BOOT", note, sizeof note);
    g_cc_boot = 0;
    static const char *const none[] = { "The game's shaders are made on your Vita, once.", "That needs a file which is not there:", "    ur0:data/libshacccg.suprx", "",
                                        "The homebrew ShaRKF00D makes it. Install ShaRKF00D,", "start it once, then start the game again.", "",
                                        "Without it most of the picture stays black." };
    static const char *const broken[] = { "The shader compiler is there, but it made none of", "the game's shaders. Its file may be damaged:", "    ur0:data/libshacccg.suprx", "",
                                          "Delete that file, start the homebrew ShaRKF00D once,", "then start the game again.", "",
                                          "Also check that the memory card is not full." };
    if (g_cc_need) return !ask("NO SHADER COMPILER FOUND", none, 8);
    if (cc_broken(g_cc.compiled, g_cc.failed)) return !ask("SHADERS COULD NOT BE MADE", broken, 8);
    return 1;
}

/* note_c: the note's colour (green: "Saved - restarting"; COMPILE SHADERS: orange cancelled / failed) */
static void draw_note(int sel, const char *note, uint32_t note_c, const char *note2)
{
    ui_begin();
    ui_header("SPECIAL CONFIGURATIONS", "DRIVER: PARALLEL LINES");
    ui_rect(32, 86, 896, 18 + ROWP * NITEMS, C_PANEL);
    for (int i = 0; i < NITEMS; ++i) {                /* R457: ROWP a row (48 up to 7 items), the last item COMPILE SHADERS */
        const int y = 96 + ROWP * i, h = ROWP - 6;
        if (i == sel) { ui_rect(40, y, 880, h, C_SEL); ui_frame(40, y, 880, h, C_SELEDGE, 2.0f); }
        else ui_rect(40, y, 880, h, C_ROW);
        char v[64];
        if (i == I_COMPILE) {                         /* an action: its value is the seen list's count */
            unsigned keys = 0, on_file = 0, dropped = 0;
            xgl_seen_stats(&keys, &on_file, &dropped);
            ui_text(60, y + (h - (g_font_ok ? 24 : 16)) / 2, g_font_ok ? 24 : 16, i == sel ? C_WHITE : 0xE6E6EAFFu, "Compile shaders");
            if (g_font_ok) snprintf(v, sizeof v, "%u programs known, %u on file", keys, on_file);
            else snprintf(v, sizeof v, "%u KNOWN, %u ON FILE", CCU(keys, 9999u), CCU(on_file, 9999u));
            ui_text_right(896, y + (h - 22) / 2, 22, i == sel ? C_WHITE : C_DIM, v);
            continue;
        }
        const srow *r = &g_rows[g_vis[i]];
        const int np = g_font_ok ? 24 : 16, vp = g_font_ok ? 22 : 16;   /* port (12-24): the longest name and value beside each other in the port's font too */
        ui_text(60, y + (h - np) / 2, np, i == sel ? C_WHITE : 0xE6E6EAFFu, r->name);
        snprintf(v, sizeof v, i == sel ? "<  %s  >" : "%s", r->labels[r->v]);
        ui_text_right(896, y + (h - vp) / 2, vp, r->v != r->dflt ? C_ACCENT : i == sel ? C_WHITE : C_DIM, v);
    }
    const int hy = 96 + ROWP * NITEMS + 22;
    ui_rect(32, hy, 896, 46, C_PANEL);
    const char *help = sel != I_COMPILE ? g_rows[g_vis[sel]].help : g_font_ok ? k_compile_help : k_compile_help8;
    if (note && note2) {                            /* the port's font: COMPILE SHADERS' counts on a second line */
        ui_text(48, hy + 5, 18, note_c, note);
        ui_text(48, hy + 25, 18, note_c, note2);
    } else {
        const char *const s = note ? note : help;
        const int px = ui_width(s, 18) > 864 ? 9 : 18;           /* port (12-24): in the port's font a long line ran off the screen */
        ui_text(48, hy + 23 - px / 2 - 1, px, note ? note_c : C_DIM, s);
    }
    static const char *const keys[] = { "CROSS", "Save & start", "CIRCLE", "Start without saving", "SQUARE", "Media player",
                                        "LEFT/RIGHT", "Change" };
    static const char *const keys_c[] = { "CROSS", "Compile shaders", "CIRCLE", "Start without saving", "SQUARE", "Media player",
                                          "UP/DOWN", "Choose" };
    static const char *const keys_c8[] = { "CROSS", "Compile", "CIRCLE", "Start, no save", "SQUARE", "Media", "UP/DOWN", "Choose" };
    ui_footer(sel != I_COMPILE ? keys : g_font_ok ? keys_c : keys_c8, 8);
    ui_show();
}
static void draw(int sel, const char *note) { draw_note(sel, note, C_GREEN, NULL); }

/* ---- the MEDIA PLAYER (SQUARE on the settings screen): every music track and cutscene of the retail game and of the
 * prototype, from dev tools' complete lists in ux0:data/DPLVita/proto/ (list_music.tsv, list_fmv.tsv; else the older
 * mapping_*.tsv), each marked when only one version has it; a third tab RETAIL + PROTO when list_combined_music.tsv is
 * there (retail's tracks plus the prototype's unique ones, matched by content). Retail's are read from
 * ux0:data/DPLVita/game/driver4.L<nn>, the prototype's from ux0:data/DPLVita/proto/driver4.L<nn>. Music plays through an
 * sceAudioOut BGM port of its own (the game's mixer is not up yet); cutscenes full screen (gxm12-14). */
#include <psp2/audioout.h>
#include "dpl_wma.h"
#include "dpl_proto_files.h"                         /* port (12-24): the prototype's raw archives, or single files (DPL Vita Files) */
enum { EX_BOTH = 0, EX_RETAIL, EX_PROTO };
typedef struct { char name[44]; char arch[4]; uint32_t off; float secs; int8_t src, exists, speech; char note[48]; } mp_entry;
enum { MP_MAX = 512 };
static mp_entry g_mp[3][2][MP_MAX];             /* [retail 0 / prototype 1 / combined 2][music 0 / videos 1] */
static int g_mpn[3][2];
static int g_has_combined;
static int mp_split(char *line, char **col, int max)
{
    int n = 0;
    for (char *p = line, *t; n < max && (t = strsep(&p, "\t\r\n")) != NULL; ) col[n++] = t;
    return n;
}
/* a display name from the IMG name: MUSIC\01.XA -> 01, TERRITORY\EUROPE\FMV\LEGAL.XMV -> LEGAL (EUROPE) */
static void mp_name(char *out, unsigned cap, const char *full)
{
    if (full[0] == '(') { snprintf(out, cap, "%s", full); return; }   /* "(unnamed driver4.Lnn 0x...)" */
    const char *nm = strrchr(full, '\\'); nm = nm ? nm + 1 : full;
    char base[40]; snprintf(base, sizeof base, "%s", nm);
    char *dot = strrchr(base, '.'); if (dot) *dot = 0;
    const char *t = strstr(full, "TERRITORY\\");
    if (t) {
        char terr[16] = { 0 }; const char *s = t + 10; int i = 0;
        while (s[i] && s[i] != '\\' && i < 15) { terr[i] = s[i]; ++i; }
        snprintf(out, cap, "%s (%s)", base, terr);
    } else snprintf(out, cap, "%s", base);
}
static float mp_bink_secs(const char *bink)       /* "BIKi 512x480 518 frames 25.000 fps ..." */
{
    const char *f = strstr(bink, " frames"), *p = strstr(bink, " fps");
    if (!f || !p) return 0.0f;
    const char *a = f; while (a > bink && a[-1] != ' ') --a;
    const char *b = p; while (b > bink && b[-1] != ' ') --b;
    const float frames = (float)atof(a), fps = (float)atof(b);
    return fps > 0 ? frames / fps : 0.0f;
}
/* list_*.tsv / mapping_*.tsv: name kind retail_archive retail_offset retail_size retail_secs|bink proto_archive proto_offset
 * proto_size proto_secs|bink [proto_frames] proto_sha1 note [exists_in] */
static void mp_load_one(const char *file, int kind)
{
    FILE *f = fopen(file, "r");
    if (!f) return;
    char line[800];
    int head = 1, c_ex = -1, c_note = -1, c_psec = kind ? 9 : 9;
    while (fgets(line, sizeof line, f)) {
        char *col[16];
        const int n = mp_split(line, col, 16);
        if (head) {                                   /* the header names the optional columns */
            head = 0;
            for (int i = 0; i < n; ++i) {
                if (!strcmp(col[i], "exists_in")) c_ex = i;
                if (!strcmp(col[i], "note")) c_note = i;
                if (!strcmp(col[i], "proto_bink") || !strcmp(col[i], "proto_seconds")) c_psec = i;
            }
            continue;
        }
        if (n < 9) continue;
        const int ex = c_ex < 0 ? -1 : c_ex >= n ? EX_BOTH : (!strcmp(col[c_ex], "retail") ? EX_RETAIL : !strcmp(col[c_ex], "proto") ? EX_PROTO : EX_BOTH);
        for (int src = 0; src < 2; ++src) {
            const int ca = src ? 6 : 2, co = src ? 7 : 3, cs = src ? c_psec : 5;
            if (ca >= n || col[ca][0] != 'L' || g_mpn[src][kind] >= MP_MAX) continue;
            if (src && strstr(col[0], "CREDITS") && kind) continue;      /* the prototype's is a silent placeholder */
            if (src && !dpl_proto_have(col[ca], (uint32_t)strtoul(col[co], NULL, 0))) continue;   /* port (12-24): only what the user has, in either form */
            mp_entry *e = &g_mp[src][kind][g_mpn[src][kind]++];
            memset(e, 0, sizeof *e);
            mp_name(e->name, sizeof e->name, col[0]);
            snprintf(e->arch, sizeof e->arch, "%.3s", col[ca]);
            e->off = (uint32_t)strtoul(col[co], NULL, 0);
            e->secs = cs < n ? (kind ? mp_bink_secs(col[cs]) : (float)atof(col[cs])) : 0.0f;
            e->src = (int8_t)src; e->exists = (int8_t)ex;
            e->speech = (int8_t)(!strcmp(col[1], "speech") ? 1 : !strcmp(col[1], "unnamed") ? 2 : 0);   /* hidden until SELECT */
            if (src && c_note >= 0 && c_note < n) snprintf(e->note, sizeof e->note, "%s", col[c_note]);
        }
    }
    fclose(f);
}
/* list_combined_music.tsv: name source archive offset size seconds kind match score note */
static void mp_load_combined(void)
{
    FILE *f = fopen(MP_ROOT "proto/list_combined_music.tsv", "r");
    if (!f) return;
    char line[700];
    while (fgets(line, sizeof line, f)) {
        char *col[12];
        const int n = mp_split(line, col, 12);
        if (n < 7 || col[2][0] != 'L' || g_mpn[2][0] >= MP_MAX) continue;
        if (!strcmp(col[1], "proto") && !dpl_proto_have(col[2], (uint32_t)strtoul(col[3], NULL, 0))) continue;   /* port (12-24) */
        mp_entry *e = &g_mp[2][0][g_mpn[2][0]++];
        memset(e, 0, sizeof *e);
        mp_name(e->name, sizeof e->name, col[0]);
        snprintf(e->arch, sizeof e->arch, "%.3s", col[2]);
        e->off = (uint32_t)strtoul(col[3], NULL, 0);
        e->secs = (float)atof(col[5]);
        e->src = (int8_t)(!strcmp(col[1], "proto"));
        e->exists = e->src ? EX_PROTO : n > 7 && col[7][0] ? EX_BOTH : EX_RETAIL;   /* retail rows: match = the prototype's copy */
        e->speech = !strcmp(col[6], "speech");
        if (n > 9) snprintf(e->note, sizeof e->note, "%s", col[9]);
    }
    fclose(f);
    g_has_combined = g_mpn[2][0] > 0;
}
static void mp_load(void)
{
    static int done;
    if (done) return;
    done = 1;
    mp_load_one(MP_ROOT "proto/list_music.tsv", 0);
    if (!g_mpn[0][0]) mp_load_one(MP_ROOT "proto/mapping_music.tsv", 0);
    if (!g_mpn[0][0]) mp_load_one(MP_ROOT "proto_music/mapping.tsv", 0);
    mp_load_one(MP_ROOT "proto/list_fmv.tsv", 1);
    if (!g_mpn[0][1]) mp_load_one(MP_ROOT "proto/mapping_fmv.tsv", 1);
    mp_load_combined();
    dpl_logf("[player] music %d retail / %d prototype / %d combined, movies %d / %d\n", g_mpn[0][0], g_mpn[1][0], g_mpn[2][0],
             g_mpn[0][1], g_mpn[1][1]);
}

/* music: a decoder feeding a BGM port from a thread of its own */
static dpl_wma *volatile g_pw;
static volatile int g_pstop;
static int g_pport = -1;
static SceUID g_pthr = -1;
static uint32_t g_prate = 44100;
static volatile uint64_t g_pframes;
static int mp_audio_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    static int16_t buf[1024 * 2];
    while (!g_pstop) {
        dpl_wma *w = g_pw;
        if (!w) break;
        const uint32_t got = dpl_wma_read(w, buf, sizeof buf, 100);
        if (!got) break;                                                /* the end of the track */
        if (got < sizeof buf) memset((uint8_t *)buf + got, 0, sizeof buf - got);
        sceAudioOutOutput(g_pport, buf);
        g_pframes += got / 4u;
    }
    return 0;
}
static void mp_stop(void)
{
    if (g_pthr >= 0) { g_pstop = 1; sceKernelWaitThreadEnd(g_pthr, NULL, NULL); sceKernelDeleteThread(g_pthr); g_pthr = -1; }
    if (g_pw) { dpl_wma_close(g_pw); g_pw = NULL; }
}
static int mp_play_music(const mp_entry *e, char *msg, unsigned cap)
{
    mp_stop();
    char path[96]; uint32_t off = e->off;
    if (!e->src || !dpl_proto_where(e->arch, e->off, path, sizeof path, &off))
        snprintf(path, sizeof path, MP_ROOT "%s/driver4.%s", e->src ? "proto" : "game", e->arch);
    dpl_wma_info info;
    dpl_wma *w = dpl_wma_open(path, off, &info);
    if (!w) { snprintf(msg, cap, "Can't open %s", path); return 0; }
    if (g_pport < 0) g_pport = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, 1024, (int)info.rate, SCE_AUDIO_OUT_MODE_STEREO);
    else if (info.rate != g_prate) { int r = (int)info.rate; sceAudioOutSetConfig(g_pport, -1, r, -1); }
    if (g_pport < 0) { dpl_wma_close(w); snprintf(msg, cap, "No audio port (%08X)", (unsigned)g_pport); g_pport = -1; return 0; }
    { int vol[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB }; sceAudioOutSetVolume(g_pport, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol); }
    g_prate = info.rate; g_pframes = 0; g_pstop = 0; g_pw = w;
    g_pthr = sceKernelCreateThread("dpl_player", mp_audio_thread, 0x10000100 - 10, 64 * 1024, 0, 0, NULL);
    if (g_pthr < 0 || sceKernelStartThread(g_pthr, 0, NULL) < 0) { mp_stop(); snprintf(msg, cap, "No player thread"); return 0; }
    msg[0] = 0;
    return 1;
}

/* a cutscene, full screen until it ends or CIRCLE (gxm12-14); its sound through the movie player's own BGM port
 * (dpl_movie.c), so the music port is released first. r326 controls: CROSS / START pause and play, LEFT / RIGHT 10 s,
 * L / R 60 s, TRIANGLE full screen or the movie's own shape, CIRCLE stop. */
#include "xk_os.h"
#include "dpl_movie.h"
static void mp_play_movie(const mp_entry *e, char *msg, unsigned cap)
{
    mp_stop();
    if (g_pport >= 0) { sceAudioOutReleasePort(g_pport); g_pport = -1; }
    char path[96]; int missing = 0; uint32_t off = e->off;
    if (!e->src || !dpl_proto_where(e->arch, e->off, path, sizeof path, &off))
        snprintf(path, sizeof path, MP_ROOT "%s/driver4.%s", e->src ? "proto" : "game", e->arch);
    xk_file *f = xk_os_open(path, 0, 0, 0, &missing);
    if (!f) { snprintf(msg, cap, "Can't open %s", path); return; }
    dpl_movie_info info;
    dpl_movie *m = dpl_movie_open(f, off, 0, &info);
    if (!m) { xk_os_close(f); snprintf(msg, cap, "%s is not a movie the player can open", e->name); return; }
    dpl_movie_set_volume(m, 32768);
    static uint8_t rows[640 * 2 * 480];
    unsigned prev = ~0u;
    char line[96];
    dpl_logf("[player] movie %s (%s): %dx%d, %d frames, %d tracks\n", e->name, e->src ? "prototype" : "retail", info.width,
             info.height, info.frames, info.tracks);
    const int fps_num = info.fps_num ? info.fps_num : 25, fps_den = info.fps_den ? info.fps_den : 1;
    const int step10 = 10 * fps_num / fps_den, step60 = 60 * fps_num / fps_den;
    const int total_s = info.frames * fps_den / fps_num;
    int fr = 1, w = 0, h = 0, have = 0;
    uint64_t shown_until = 0;                      /* the controls bar fades out 3 s after the last button */
    while (fr <= info.frames) {
        SceCtrlData pad; memset(&pad, 0, sizeof pad);
        sceCtrlPeekBufferPositive(0, &pad, 1);
        const unsigned down = prev == ~0u ? 0u : pad.buttons & ~prev;
        prev = pad.buttons;
        const uint64_t now = sceKernelGetProcessTimeWide();
        if (down) shown_until = now + 3000000u;
        if (down & SCE_CTRL_CIRCLE) break;
        if (down & SCE_CTRL_TRIANGLE) dpl_render_picture_fit = !dpl_render_picture_fit;
        if (down & (SCE_CTRL_CROSS | SCE_CTRL_START)) dpl_movie_pause(m, !dpl_movie_paused(m));
        int jump = 0;
        if (down & SCE_CTRL_LEFT) jump = -step10;
        if (down & SCE_CTRL_RIGHT) jump = step10;
        if (down & SCE_CTRL_LTRIGGER) jump = -step60;
        if (down & SCE_CTRL_RTRIGGER) jump = step60;
        if (jump) {
            int to = dpl_movie_frame(m) + jump;
            if (to < 1) to = 1;
            if (to > info.frames) to = info.frames;
            if (dpl_movie_seek(m, to) == 0) { fr = to; have = 0; }
        }
        if (!dpl_movie_paused(m) || !have) {
            if (dpl_movie_frame(m) != fr && dpl_movie_goto(m, fr) != 0) { ++fr; continue; }
            if (!dpl_movie_paused(m) && dpl_movie_wait(m, fr)) { sceKernelDelayThread(2000); continue; }
            if (!dpl_movie_picture(m, &w, &h) || w <= 0 || h <= 0) { ++fr; continue; }
            if (w > 640) w = 640;
            if (h > 480) h = 480;
            for (int r = 0; r < h; ++r) dpl_movie_row_422(m, r, rows + (size_t)r * (size_t)(w & ~1) * 2u, 0);
            have = 1;
        } else sceKernelDelayThread(16000);              /* paused: the same picture, the controls still read */
        ui_begin();
        if (dpl_movie_paused(m) || now < shown_until || fr < 2 * fps_num / fps_den) {
            const int t = fr * fps_den / fps_num;
            ui_rect(0, 444, 960, 100, C_SHADE);
            snprintf(line, sizeof line, "%s%s", dpl_movie_paused(m) ? "PAUSED  -  " : "", e->name);
            ui_text(32, 452, 24, dpl_movie_paused(m) ? C_ACCENT : C_WHITE, line);
            ui_badge(928, 456, e->src ? C_ORANGE : C_BLUE, e->src ? "PROTOTYPE" : "RETAIL");
            ui_rect(32, 488, 896, 8, C_BAR);
            const int fillw = info.frames ? (int)((int64_t)896 * fr / info.frames) : 0;
            ui_rect(32, 488, fillw, 8, C_HEAD2);
            snprintf(line, sizeof line, "%d:%02d", t / 60, t % 60);
            ui_text(32, 502, 16, C_DIM, line);
            snprintf(line, sizeof line, "%d:%02d", total_s / 60, total_s % 60);
            ui_text_right(928, 502, 16, C_DIM, line);
            static const char *const mk[] = { "CROSS", "pause", "LEFT/RIGHT", "10 s", "L/R", "60 s", "TRIANGLE", "fit", "CIRCLE", "stop" };
            ui_keys(480 - ui_keys(0, 0, mk, 10, 0) / 2, 518, mk, 10, 1);
        }
        dpl_render_ui_show(g_ui, g_un, rows, w & ~1, h, (w & ~1) * 2);
        if (!dpl_movie_paused(m)) ++fr;
    }
    dpl_movie_close(m);
    xk_os_close(f);
    snprintf(msg, cap, "Played %s", e->name);
}

/* the list of tab `tab` as shown (speech hidden unless asked): pointers into g_mp, music first then movies */
static const mp_entry *g_view[2 * MP_MAX];
static int mp_view(int tab, int speech)
{
    int n = 0;
    for (int k = 0; k < 2; ++k)
        for (int i = 0; i < g_mpn[tab][k]; ++i)
            if (speech || !g_mp[tab][k][i].speech) g_view[n++] = &g_mp[tab][k][i];
    return n;
}
static int mp_is_video(const mp_entry *e, int tab) { return e >= &g_mp[tab][1][0] && e < &g_mp[tab][1][MP_MAX]; }

static void media_player(void)
{
    mp_load();
    int tab = 0, sel = 0, top = 0, speech = 0;
    const mp_entry *playing = NULL;
    char msg[96] = "";
    unsigned prev = ~0u;
    enum { ROWS = 11, ROWH = 30 };                /* port (12-24): was 12, and the now-playing line lay under the controls line */
    static const char *const k_tab[3] = { "RETAIL", "PROTOTYPE", "RETAIL + PROTO" };
    for (;;) {
        SceCtrlData pad; memset(&pad, 0, sizeof pad);
        sceCtrlPeekBufferPositive(0, &pad, 1);
        const unsigned b = pad.buttons, down = prev == ~0u ? 0u : b & ~prev;
        prev = b;
        const int ntabs = g_has_combined ? 3 : 2;
        if (down & SCE_CTRL_RTRIGGER) { tab = (tab + 1) % ntabs; sel = top = 0; }
        if (down & SCE_CTRL_LTRIGGER) { tab = (tab + ntabs - 1) % ntabs; sel = top = 0; }
        if (down & SCE_CTRL_SELECT) { speech = !speech; sel = top = 0; }
        const int total = mp_view(tab, speech);
        if (total) {
            if (down & SCE_CTRL_UP) sel = (sel + total - 1) % total;
            if (down & SCE_CTRL_DOWN) sel = (sel + 1) % total;
            if (down & SCE_CTRL_LEFT) sel = sel >= 10 ? sel - 10 : 0;
            if (down & SCE_CTRL_RIGHT) sel = sel + 10 < total ? sel + 10 : total - 1;
        }
        if (down & SCE_CTRL_SQUARE) { mp_stop(); playing = NULL; msg[0] = 0; }
        if (down & SCE_CTRL_CIRCLE) {                  /* the port too: the game's movie player opens a BGM port of its own */
            mp_stop();
            if (g_pport >= 0) { sceAudioOutReleasePort(g_pport); g_pport = -1; }
            return;
        }
        if ((down & SCE_CTRL_CROSS) && total) {
            const mp_entry *e = g_view[sel];
            if (!mp_is_video(e, tab)) { if (mp_play_music(e, msg, sizeof msg)) playing = e; }
            else { mp_play_movie(e, msg, sizeof msg); playing = NULL; prev = ~0u; }
        }
        if (playing && g_pw && g_pthr >= 0 && dpl_wma_finished(g_pw)) { mp_stop(); playing = NULL; snprintf(msg, sizeof msg, "Finished"); }
        if (sel < top) top = sel;
        if (sel >= top + ROWS) top = sel - ROWS + 1;

        /* the screen */
        char s[96];
        ui_begin();
        ui_header("MEDIA PLAYER", speech ? "SPEECH + UNNAMED SHOWN" : NULL);
        int tx = 32;                                   /* the tabs */
        for (int t = 0; t < ntabs; ++t) {
            const int tw = ui_width(k_tab[t], 18) + 28;
            ui_rect(tx, 78, tw, 30, t == tab ? C_HEAD2 : C_ROW);
            if (t == tab) ui_frame(tx, 78, tw, 30, C_SELEDGE, 2.0f);
            ui_text(tx + 14, 84, 18, t == tab ? C_WHITE : C_DIM, k_tab[t]);
            tx += tw + 10;
        }
        snprintf(s, sizeof s, "%d entries", total);
        ui_text_right(928, 86, 16, C_DIM, s);
        ui_rect(32, 116, 896, 8 + ROWH * ROWS, C_PANEL);
        if (!total) ui_text(52, 136, 20, C_DIM, tab == 1 ? "No prototype files: ux0:data/DPLVita/proto" : "No lists: ux0:data/DPLVita/proto/*.tsv");
        for (int r = 0; r < ROWS && top + r < total; ++r) {
            const int i = top + r, y = 120 + ROWH * r;
            const mp_entry *e = g_view[i];
            const int vid = mp_is_video(e, tab), on = e == playing;
            if (i == sel) { ui_rect(36, y, 888, ROWH - 2, C_SEL); ui_frame(36, y, 888, ROWH - 2, C_SELEDGE, 1.5f); }
            ui_rect(48, y + 5, 58, 18, vid ? 0x5A3DB0FFu : 0x2F6E4AFFu);     /* the kind tag */
            ui_text(54, y + 7, 13, C_WHITE, vid ? "VIDEO" : "MUSIC");
            ui_text(120, y + 4, 20, on ? C_GREEN : i == sel ? C_WHITE : 0xE6E6EAFFu, e->name);
            int xr = 916;
            if (e->secs > 0) {
                snprintf(s, sizeof s, "%d:%02d", (int)e->secs / 60, (int)e->secs % 60);
                ui_text_right(xr, y + 6, 16, C_DIM, s);
                xr -= ui_width(s, 16) + 12;
            }
            if (e->exists == EX_BOTH) xr = ui_badge(xr, y + 4, 0x2E8B57FFu, "RETAIL + PROTO") - 8;
            else if (e->exists == EX_RETAIL) xr = ui_badge(xr, y + 4, C_BLUE, "RETAIL ONLY") - 8;
            else if (e->exists == EX_PROTO) xr = ui_badge(xr, y + 4, C_ORANGE, tab == 2 ? "FROM THE PROTOTYPE" : "PROTO ONLY") - 8;
            if (e->speech) ui_badge(xr, y + 4, 0x55555FFFu, e->speech == 2 ? "UNNAMED" : "SPEECH");
        }
        if (total > ROWS) {                            /* a scroll bar */
            const int bh = 8 + ROWH * ROWS, th = bh * ROWS / total, ty = 116 + bh * top / total;
            ui_rect(930, 116, 4, bh, C_BAR);
            ui_rect(930, ty, 4, th < 12 ? 12 : th, C_DIM);
        }
        /* the now-playing / note line */
        const int ny = 132 + ROWH * ROWS;
        ui_rect(32, ny, 896, 44, C_PANEL);
        if (playing && g_pw) {
            const unsigned t = (unsigned)(g_pframes / (g_prate ? g_prate : 44100));
            snprintf(s, sizeof s, "Now playing: %s", playing->name);
            ui_text(48, ny + 4, 18, C_GREEN, s);
            const int len = playing->secs > 0 ? (int)playing->secs : 0;
            ui_rect(48, ny + 30, 760, 6, C_BAR);
            if (len) ui_rect(48, ny + 30, (int)(760u * (t < (unsigned)len ? t : (unsigned)len) / (unsigned)len), 6, C_GREEN);
            snprintf(s, sizeof s, "%u:%02u / %d:%02d", t / 60, t % 60, len / 60, len % 60);
            ui_text_right(916, ny + 22, 16, C_DIM, s);
        } else if (msg[0]) ui_text(48, ny + 13, 18, C_ORANGE, msg);
        else if (sel < total && g_view[sel]->note[0]) ui_text(48, ny + 13, 18, C_DIM, g_view[sel]->note);
        const char *const keys[] = { "CROSS", "Play", "SQUARE", "Stop", "L/R", "Tab", "SELECT", speech ? "Hide speech" : "Show speech", "CIRCLE", "Back" };
        ui_footer(keys, 10);
        ui_show();
    }
}

/* r324: how the screen is asked for.
 *   - The LiveArea's SPECIAL CONFIGURATIONS button: its liveitem's target is psla:-settings (the form homebrew such as
 *     EasyVPK / ONEMenu use; r321's psgm:play URI did nothing); the app gets it as SceAppUtil's LiveArea event
 *     (type 5) at its start, parsed by sceAppUtilAppEventParseLiveArea.
 *   - L + R held while the game starts: sampled every 20 ms by a thread of its own from the renderer's start to the end
 *     of the image's load (r321 looked once, at one instant, and missed it). */
#include <psp2/apputil.h>
static volatile int g_lr, g_lr_stop;
static SceUID g_lr_thr = -1;
static int lr_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    while (!g_lr_stop) {
        SceCtrlData pad; memset(&pad, 0, sizeof pad);
        sceCtrlPeekBufferPositive(0, &pad, 1);
        if ((pad.buttons & (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER)) == (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER)) g_lr = 1;
        sceKernelDelayThread(20000);
    }
    return 0;
}
void dpl_settings_prepare(void)
{
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_DIGITAL);
    g_lr_thr = sceKernelCreateThread("dpl_settings_lr", lr_thread, 0x10000100, 16 * 1024, 0, 0, NULL);
    if (g_lr_thr >= 0 && sceKernelStartThread(g_lr_thr, 0, NULL) < 0) { sceKernelDeleteThread(g_lr_thr); g_lr_thr = -1; }
}
static int livearea_asked(void)
{
    SceAppUtilInitParam init; SceAppUtilBootParam boot;
    memset(&init, 0, sizeof init); memset(&boot, 0, sizeof boot);
    const int r = sceAppUtilInit(&init, &boot);
    SceAppUtilAppEventParam ev; memset(&ev, 0, sizeof ev);
    if (sceAppUtilReceiveAppEvent(&ev) < 0) { dpl_logf("[settings] no app event (init 0x%08X)\n", (unsigned)r); return 0; }
    if (ev.type != 0x05) return 0;                  /* 5: started from a LiveArea item */
    char buf[2048] = { 0 };
    sceAppUtilAppEventParseLiveArea(&ev, buf);
    dpl_logf("[settings] LiveArea event: %s\n", buf);
    return strstr(buf, "-settings") != NULL;
}
static int wanted(void)
{
    if (g_lr_thr >= 0) { g_lr_stop = 1; sceKernelWaitThreadEnd(g_lr_thr, NULL, NULL); sceKernelDeleteThread(g_lr_thr); g_lr_thr = -1; }
    if (livearea_asked()) return 1;
    SceCtrlData pad; memset(&pad, 0, sizeof pad);
    sceCtrlPeekBufferPositive(0, &pad, 1);
    if ((pad.buttons & (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER)) == (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER)) g_lr = 1;
    if (g_lr) dpl_logf("[settings] L + R held at the start\n");
    return g_lr;
}

/* r330, the user 10-26: with no font files in ux0:data/DPLVita/font, the font is made from the game's own FONT.BNK
 * (ux0:data/DPLVita/game) - dev tools' proto_media.py font in C (decomp/results/devtools_media/proto_media.py:
 * read_index, oat, chunks, unswizzle, font_read) - written to that folder once and loaded from it.
 *   DRIVER4.IMG: "IMG4", count, key, bytes; the table (12 bytes an entry: name hash, archive | offset >> 3, size)
 *   ciphered by a running subtracted key. FONT.BNK: CHNK { FONT: CHNK { MDXB (XBMP block at +0x1000, its data 0x1000
 *   later: two 256x256 P8 Xbox-swizzled pages, then two 256-colour BGRA palettes), FBNK (16-byte header with the
 *   glyph count at +4, 8-byte glyphs, then 52 x 52 kerning bytes) } } */
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
static uint32_t oat_hash(const char *s)
{
    uint32_t h = 0;
    for (; *s; ++s) { h += (uint32_t)(int32_t)(signed char)*s; h *= 0x401u; h ^= h >> 6; }
    h *= 9u; h ^= h >> 11;
    return h * 0x8001u;
}
static uint8_t *read_range(const char *path, uint64_t off, uint32_t size)
{
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return NULL;
    uint8_t *b = malloc(size ? size : 1);
    int ok = b && sceIoLseek(fd, (SceOff)off, SCE_SEEK_SET) == (SceOff)off;
    for (uint32_t got = 0; ok && got < size; ) {
        const int r = sceIoRead(fd, b + got, size - got);
        if (r <= 0) ok = 0; else got += (uint32_t)r;
    }
    sceIoClose(fd);
    if (!ok) { free(b); return NULL; }
    return b;
}
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
/* a CHNK container at base: the offset (from d) and size of chunk tag, 0 when there is none */
static uint32_t chunk_find(const uint8_t *d, uint32_t n, uint32_t base, const char *tag, uint32_t *size)
{
    if (base + 16 > n || memcmp(d + base, "CHNK", 4)) return 0;
    const uint32_t cnt = rd32(d + base + 12);
    for (uint32_t i = 0; i < cnt && base + 32 + 16 * i <= n; ++i) {
        const uint8_t *e = d + base + 16 + 16 * i;
        if (!memcmp(e, tag, 4)) {
            const uint32_t off = base + rd32(e + 4), sz = rd32(e + 12);
            if (off >= n || sz > n - off) return 0;
            *size = sz;
            return off;
        }
    }
    return 0;
}
static int write_all(const char *path, const void *p, uint32_t n)
{
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return 0;
    const int w = sceIoWrite(fd, p, n);
    sceIoClose(fd);
    return w == (int)n;
}
static int font_from_game(const char *outdir)
{
    uint8_t hdr[16];
    SceUID fd = sceIoOpen(MP_ROOT "game/driver4.img", SCE_O_RDONLY, 0);
    if (fd < 0) { dpl_logf("[settings] [fail] font: no " MP_ROOT "game/driver4.img (0x%08X)\n", (unsigned)fd); return 0; }
    const int hr = sceIoRead(fd, hdr, 16);
    sceIoClose(fd);
    if (hr != 16 || memcmp(hdr, "IMG4", 4)) { dpl_logf("[settings] [fail] font: driver4.img is not an IMG4 index\n"); return 0; }
    const uint32_t count = rd32(hdr + 4), nbytes = rd32(hdr + 12);
    if (nbytes > (8u << 20) || (uint64_t)count * 12u > nbytes) { dpl_logf("[settings] [fail] font: index size %u / %u\n", count, nbytes); return 0; }
    uint8_t *t = read_range(MP_ROOT "game/driver4.img", 16, nbytes);
    if (!t) { dpl_logf("[settings] [fail] font: index not read\n"); return 0; }
    uint8_t k = 0x1B;
    for (uint32_t i = 0; i < nbytes; ++i) { t[i] = (uint8_t)(t[i] - k); k = (uint8_t)(k + ((i & 31) < 7 ? 0x15 : 0x0B)); }
    const uint32_t want = oat_hash("TERRITORY\\EUROPE\\LOCALE\\ENGLISH\\FONTS\\FONT.BNK");
    uint32_t loc = 0, size = 0; int found = 0;
    for (uint32_t i = 0; i < count; ++i)
        if (rd32(t + 12 * i) == want) { loc = rd32(t + 12 * i + 4); size = rd32(t + 12 * i + 8); found = 1; break; }
    free(t);
    if (!found || !size || size > (4u << 20)) { dpl_logf("[settings] [fail] font: FONT.BNK not in the index\n"); return 0; }
    const unsigned arch = loc & 0xFFu;
    char path[96];
    snprintf(path, sizeof path, MP_ROOT "game/driver4.L%u%u", arch / 9u, arch % 9u);
    uint8_t *d = read_range(path, (uint64_t)(loc & 0xFFFFFF00u) << 3, size);
    if (!d) { dpl_logf("[settings] [fail] font: %s not read\n", path); return 0; }
    int ok = 0;
    uint32_t fsz, msz, bsz;
    const uint32_t f_off = chunk_find(d, size, 0, "FONT", &fsz);
    const uint32_t m_off = f_off ? chunk_find(d, size, f_off, "MDXB", &msz) : 0;
    const uint32_t b_off = f_off ? chunk_find(d, size, f_off, "FBNK", &bsz) : 0;
    const uint32_t data = m_off + 0x2000u;
    if (!m_off || !b_off || m_off + 0x1004u > size || memcmp(d + m_off + 0x1000u, "XBMP", 4) || data + 0x20800u > size || b_off + 16u > size) {
        dpl_logf("[settings] [fail] font: FONT.BNK's layout not as expected (FONT %X MDXB %X FBNK %X)\n", f_off, m_off, b_off);
        free(d); return 0;
    }
    sceIoMkdir(outdir, 0777);
    static uint8_t rgba[256 * 256 * 4];
    ok = 1;
    for (int p = 0; p < 2 && ok; ++p) {
        const uint8_t *src = d + data + 0x10000u * (unsigned)p, *pal = d + data + 0x20000u + 0x400u * (unsigned)p;
        for (unsigned y = 0; y < 256; ++y)
            for (unsigned x = 0; x < 256; ++x) {
                unsigned i = 0, b = 0, xx = x, yy = y;   /* Morton order, x bit first */
                while (xx || yy) { i |= (xx & 1u) << b++; xx >>= 1; i |= (yy & 1u) << b++; yy >>= 1; }
                const uint8_t *c = pal + 4u * src[i];
                uint8_t *o = rgba + 4u * (y * 256u + x);
                o[0] = c[2]; o[1] = c[1]; o[2] = c[0]; o[3] = c[3];
            }
        snprintf(path, sizeof path, "%s/font_page%d.rgba", outdir, p);
        ok = write_all(path, rgba, sizeof rgba);
    }
    const uint32_t ng = rd16(d + b_off + 4);
    if (ok && b_off + 16u + 8u * ng + 52u * 52u > size) ok = 0;
    static char txt[24 * 1024];
    if (ok) {   /* the tsv proto_media.py writes; the renderer reads code, page, x, y, w, h, xoff, yoff (the char column skipped) */
        unsigned o = (unsigned)snprintf(txt, sizeof txt, "char\tcode\tpage\tx\ty\tw\th\txoff\tyoff\tadvance\tflag\n");
        for (uint32_t i = 0; i < ng && o < sizeof txt - 80; ++i) {
            const uint8_t *g = d + b_off + 16u + 8u * i;
            const unsigned ch = rd16(g), wh = rd16(g + 2), of = rd16(g + 6);
            const int w = (int)(wh & 0x3Fu), h = (int)((wh >> 6) & 0x3Fu), xoff = (int)(of & 0x1Fu);
            const int yoff = (int)((of >> 5) & 0x1Fu) - (int)((of >> 10) & 0x1Fu);
            o += (unsigned)snprintf(txt + o, sizeof txt - o, "%c\t0x%04X\t%u\t%u\t%u\t%d\t%d\t%d\t%d\t%d\t%u\n",
                                    ch > 0x20 && ch < 0x7F ? (char)ch : '-', ch, wh >> 12, g[4], g[5], w, h, xoff, yoff, w + xoff, of >> 15);
        }
        snprintf(path, sizeof path, "%s/font_glyphs.tsv", outdir);
        ok = write_all(path, txt, o);
    }
    if (ok) {
        const uint8_t *kern = d + b_off + 16u + 8u * ng;
        unsigned o = (unsigned)snprintf(txt, sizeof txt, "prev\\cur");
        for (int j = 0; j < 52; ++j) o += (unsigned)snprintf(txt + o, sizeof txt - o, "\t%c", j < 26 ? 'A' + j : 'a' + j - 26);
        txt[o++] = '\n';
        for (int i = 0; i < 52 && o < sizeof txt - 400; ++i) {
            o += (unsigned)snprintf(txt + o, sizeof txt - o, "%c", i < 26 ? 'A' + i : 'a' + i - 26);
            for (int j = 0; j < 52; ++j) o += (unsigned)snprintf(txt + o, sizeof txt - o, "\t%u", kern[i * 52 + j]);
            txt[o++] = '\n';
        }
        snprintf(path, sizeof path, "%s/font_kerning.tsv", outdir);
        ok = write_all(path, txt, o);
    }
    free(d);
    dpl_logf("[settings] font: %s from the game's FONT.BNK (L%02u, %u bytes, %u glyphs) into %s\n", ok ? "made" : "[fail] not made",
             arch, size, ng, outdir);
    return ok;
}

/* port (12-26, the user: "does the game automatically extract the font for the special config / in game menu"): at every start, so the loading screen
 * and the in-game menu have the game's font too, not only SPECIAL CONFIGURATIONS (r330). Made once, from the player's own files */
static void boot_font(void)
{
    static const char *const f[] = { "font_page0.rgba", "font_page1.rgba", "font_glyphs.tsv", "font_kerning.tsv" };
    int have = 1;
    for (unsigned i = 0; i < sizeof f / sizeof f[0]; ++i) {
        char p[96]; SceIoStat st;
        snprintf(p, sizeof p, "%s/%s", MP_ROOT "font", f[i]);
        if (sceIoGetstat(p, &st) < 0 || st.st_size <= 0) have = 0;
    }
    g_font_ok = have && dpl_render_font_load(MP_ROOT "font") == 0;
    if (!g_font_ok && font_from_game(MP_ROOT "font")) g_font_ok = dpl_render_font_load(MP_ROOT "font") == 0;   /* r330 */
    dpl_logf("[settings] the game's font: %s\n", g_font_ok ? "loaded" : "not there (" MP_ROOT "font) - the port's font");
}
static void special_configurations(void);
int dpl_settings_boot(void)
{
    boot_font();
    dpl_loading(LD_FONT);
    if (!shaders_at_boot()) return 0;           /* R457: COMPILE SHADERS AT BOOT (done for this eboot: two small files read) */
    if (wanted()) special_configurations();
    dpl_loading(100);
    dpl_loading_end();
    return 1;
}
static void special_configurations(void)
{
    dpl_logf("[settings] SPECIAL CONFIGURATIONS (the LiveArea button or L + R at start)\n");
    read_file(ENV_FILE, g_env, sizeof g_env);
    read_file(OPT_FILE, g_opt, sizeof g_opt);
    g_nvis = 0;
    for (int i = 0; i < NROWS; ++i) {           /* the current value: the label whose value the file holds (none = the default) */
        row_read(&g_rows[i]);
        if (!g_rows[i].show || g_rows[i].show()) g_vis[g_nvis++] = i;
    }
    int sel = 0; unsigned prev = ~0u;
    static char cnote[128];
    const char *note = NULL;                    /* R457: COMPILE SHADERS' result line, until the next button */
    uint32_t note_c = C_GREEN;                  /* its colour: green done, orange cancelled / failed */
    for (;;) {
        SceCtrlData pad; memset(&pad, 0, sizeof pad);
        sceCtrlPeekBufferPositive(0, &pad, 1);
        const unsigned b = pad.buttons, down = prev == ~0u ? 0u : b & ~prev;
        prev = b;
        if (down) note = NULL;
        if (down & SCE_CTRL_UP) sel = (sel + NITEMS - 1) % NITEMS;
        if (down & SCE_CTRL_DOWN) sel = (sel + 1) % NITEMS;
        srow *const sr = sel < g_nvis ? &g_rows[g_vis[sel]] : NULL;
        if (sr && (down & SCE_CTRL_LEFT)) sr->v = (sr->v + sr->n - 1) % sr->n;
        if (sr && (down & SCE_CTRL_RIGHT)) sr->v = (sr->v + 1) % sr->n;
        if (down & SCE_CTRL_CIRCLE) { dpl_logf("[settings] left without saving\n"); return; }
        if ((down & SCE_CTRL_CROSS) && sel == I_COMPILE) {   /* R457: COMPILE SHADERS, then back here with its result */
            note_c = compile_shaders("COMPILE SHADERS", cnote, sizeof cnote) == 1 ? C_GREEN : C_ORANGE;
            note = cnote; prev = ~0u;           /* the CIRCLE that stopped it is not "start without saving" */
        } else if (down & SCE_CTRL_CROSS) break;
        if (down & SCE_CTRL_SQUARE) { media_player(); prev = ~0u; }   /* r323 */
        draw_note(sel, note, note_c, g_cc8[0] ? g_cc8 : NULL);   /* g_cc8: only in the port's font */
    }
    int env_changed = 0, opt_changed = 0;
    for (int i = 0; i < NROWS; ++i) {
        srow *r = &g_rows[i];
        if (r->v == r->was) continue;
        const int env = !strcmp(r->file, ENV_FILE);
        row_write(r);
        if (env) env_changed = 1; else opt_changed = 1;
        dpl_logf("[settings] %s = %s\n", r->name, r->labels[r->v]);
    }
    if (opt_changed) write_file(OPT_FILE, g_opt);
    if (env_changed) {
        write_file(ENV_FILE, g_env);
        draw(sel, "Saved - restarting so the new settings take effect");
        dpl_log_flush();
        sceKernelDelayThread(500 * 1000);
        sceAppMgrLoadExec("app0:eboot.bin", NULL, NULL);   /* the boot settings are read at the very start */
    }
}

/* R479 (port, 12-22): a message instead of the game (dpl_main.c load_program: the game's files are missing, or another
 * version), before the guest exists. Until CROSS, CIRCLE or START, pressed after the screen is up. The port's font is
 * 16 px a char at this size: at most 56 chars a line (test/chk_msg.py) */
static int message(const char *title, const char *const *line, int n, const char *const *keys, int nkeys)
{
    const int font = g_font_ok;
    int r = -1;
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_DIGITAL);
    g_font_ok = 0;
    for (unsigned prev = ~0u; r < 0;) {
        SceCtrlData pad; memset(&pad, 0, sizeof pad);
        sceCtrlPeekBufferPositive(0, &pad, 1);
        const unsigned down = prev == ~0u ? 0u : pad.buttons & ~prev;
        prev = pad.buttons;
        if (down & (SCE_CTRL_CROSS | SCE_CTRL_START)) r = 1;
        else if (down & SCE_CTRL_CIRCLE) r = 0;
        ui_begin();
        ui_header(title, NULL);
        for (int i = 0; i < n; ++i) if (line[i][0]) ui_text(32, 110 + i * 40, 16, i ? C_WHITE : C_ACCENT, line[i]);
        ui_footer(keys, nkeys);
        ui_show();
    }
    g_font_ok = font;
    return r;
}
void dpl_settings_message(const char *title, const char *const *line, int n)
{
    static const char *const keys[] = { "CROSS", "CLOSE" };
    message(title, line, n, keys, 2);
}
static int ask(const char *title, const char *const *line, int n)   /* port (12-26) */
{
    static const char *const keys[] = { "CROSS", "CLOSE THE GAME", "CIRCLE", "START ANYWAY" };
    const int r = message(title, line, n, keys, 4);
    dpl_logf("[settings] %s: %s\n", title, r ? "the player closes the game" : "the player starts the game anyway");
    return r;
}
