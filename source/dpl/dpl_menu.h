/* dpl_menu.h - the port's own options menu (dpl_menu.c), drawn by the renderer (dpl_render_vgl.c).
 *
 * Opened with SELECT + CIRCLE, or a tap in the front screen's top-left corner; while it is open the game is
 * held at its frame boundary (xd3d_r_present) and the last frame is shown under the menu. Pages: the game's
 * performance knobs, the port's switches, and the game's own developer table (0x3E50D0). The settings are kept
 * in ux0:data/DPLVita/options.txt and applied at every frame boundary. */
#ifndef DPL_MENU_H
#define DPL_MENU_H
#include <stdint.h>

/* One piece of text on the screen, in 960x544 pixels from the top left; scale 1 = 8 px glyphs. */
enum { DPL_TXT_WHITE, DPL_TXT_YELLOW, DPL_TXT_CYAN, DPL_TXT_GREY, DPL_TXT_GREEN, DPL_TXT_RED, DPL_TXT_ORANGE, DPL_TXT_COLOURS };
typedef struct { int16_t x, y; uint8_t scale, colour; char text[80]; } dpl_text_item;
typedef struct { uint8_t kind, font; int16_t x, y, w, h; uint32_t rgba; float scale; const char *text; } dpl_ui_item;   /* see dpl_render_ui_show below */

/* The pad layer (xk_os_vita_dpl.c, game thread, every poll): the Vita buttons and whether the front panel is
 * touched in its top-left corner. May clear buttons the game must not see; returns 1 while the game is to get a
 * neutral pad (the menu opening, open, or its buttons still held after it closed). */
int dpl_menu_pad(unsigned *vita_buttons, int corner_touch);
/* The frame boundary (xd3d_r_present, game thread): loads options.txt once, applies the settings, and runs the
 * menu while it is open (returns when it is closed). */
void dpl_menu_frame(void);

/* The renderer's side (dpl_render_vgl.c) */
void dpl_render_menu_show_ui(const dpl_ui_item *ui, unsigned un, const dpl_text_item *items, unsigned n, int panel);   /* r392: as dpl_render_menu_show, drawn from ui (the game's font) if it can, else from items */
void dpl_render_menu_show(const dpl_text_item *items, unsigned n, int panel);   /* the last frame + items, shown now */
/* r323 (gxm12): one YUY2 picture (w x h, pitch bytes a row) fitted to the screen with the items over it, shown now -
 * the SETTINGS screen's movie player, before the game runs */
void dpl_render_picture_show(const uint8_t *yuy2, int w, int h, int pitch, const dpl_text_item *items, unsigned n);
extern int dpl_render_picture_fit;   /* r325 (gxm13): 1 the picture stretched over the whole screen, 0 its own aspect with bars */
/* gxm14: the pre-boot screens' own UI (vita/dpl_settings.c), in 960x544 pixels from the top left, drawn in order.
 *  kind 0 a filled rect (x, y, w, h), 1 its outline (scale = line width in pixels, 1 when <= 0), 2 text at (x, y) = the
 *  first line's top-left ('
' starts a line); font 1 the game's menu font (dpl_render_font_load; 28 px lines at scale 1),
 *  0 the port's 8 px one (8 * scale px). rgba = 0xRRGGBBAA, the colour the font's white is drawn in (text: the game's
 *  glyphs keep their dark outline). In game-font text the escapes .. are the pad icons, drawn untinted:
 *   cross (the Xbox A),  circle (B),  square (X),  triangle (Y),  start,  select (back). */
/* port (12-24): kind 3 = one of our own button pictures at (x, y) = its top left, w = DPL_UII_*, scale 1 when <= 0 (one texel a pixel), not tinted; it needs
 * neither font. dpl_render_ui_icon_size: its size at scale 1, 0 for a number that is none */
enum { DPL_UII_CROSS, DPL_UII_CIRCLE, DPL_UII_SQUARE, DPL_UII_TRIANGLE, DPL_UII_L, DPL_UII_R, DPL_UII_SELECT, DPL_UII_START, DPL_UII_PAD, DPL_UII_PAD_LR, DPL_UII_PAD_UD, DPL_UII_N };
int dpl_render_ui_icon_size(int icon, int *w, int *h);
int dpl_render_font_load(const char *dir);   /* 0 ok: font_page0/1.rgba, font_glyphs.tsv, font_kerning.tsv from dir */
/* one frame: black, or the YUY2 picture (yuy2 != NULL, as dpl_render_picture_show, dpl_render_picture_fit), the items
 * over it in order, shown now (main thread, before the game runs) */
void dpl_render_ui_show(const dpl_ui_item *items, unsigned n, const uint8_t *yuy2, int w, int h, int pitch);
int dpl_render_text_width(const char *text, int font, float scale);   /* pixels, the widest line */
void dpl_render_osd(const char *text);         /* a line in the top-left corner of every frame ("" none) */
void dpl_render_rate(float *fps, float *ms);   /* the last second's frame rate and frame time */
enum { DPL_RS_SETUP_RT, DPL_RS_DEFER_INPUTS, DPL_RS_DEFER_TEX, DPL_RS_VSC_DELTA, DPL_RS_ZCLIP, DPL_RS_VSFIX,
       DPL_RS_PICTURE,                            /* PICTURE: 0 native 960x544, 1 640x480 cropped, 2 4:3 with bars */
       DPL_RS_GXD,                                /* DRAW PATH: 0 vitaGL, 1 GXM direct (dpl_gxd.inc) */
       DPL_RS_SCALE_GAME,                         /* RENDER SCALE IN GAME: 0..4 = 100/90/75/67/50%, 5 DYNAMIC (native picture) */
       DPL_RS_SCALE_MENU,                         /* RENDER SCALE IN MENUS: 0..3 = 100/90/75/67% */
       DPL_RS_DRAWN,                              /* read only: the next frame's drawn size, width << 16 | height */
       DPL_RS_FRAME,                              /* read only: the next frame is 0 in game, 1 a menu, 2 the pause menu */
       DPL_RS_STATE };                            /* read only: the game's state id (0x93 racing), -1 not readable */
int dpl_render_get(int which);
void dpl_render_set(int which, int v);          /* game thread, at the frame boundary */
#endif
