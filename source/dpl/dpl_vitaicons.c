/* VITA BUTTON ICONS (Port, 2026-12-24, the user's pick: style B, Vita drawings for the touch spots, a Vita as the save icon). Pictures only: no game state.
 *
 * THE TEXTS. Every text the game draws goes through 0x1D9A60 (the layout: thiscall font, ret 8, args text, wrap) from a copy in the font object's own
 * buffer (font + 0x3670, 0x2FC bytes). The buttons are characters (U+2460 A, 2461 X, 2462 Y, 2463 B, 2464 White, 2465 Black, 2466 / 2467 the triggers, 2468 Back,
 * 2469 Start, 246A left stick, 246B pad, 2480..2483 arrows, 2484..248F the other languages' triggers and sticks) in the font's table of 188 records of 8
 * bytes, sorted by character: u16 character, u16 width | height << 6 | page << 12, u8 x, u8 y, u8 x offset | (y offset << 5 ...).
 * The three fonts of the game (menus, 1978, 2006) have the same 28 button records at the same place (159..186), and their second page (256 x 256 P8, 0x11010
 * bytes before the table) holds nothing but button pictures (empty in the 2006 font). So: our 28 records point into the second page, and the renderer
 * shows our own page for it (512 x 512, two texels a unit; only the first quarter is used). No letter and no other record is touched.
 * A new level brings its font again: the records are looked at before every layout (two reads) and put in again.
 *
 * THE STICK CLICK. The Vita's sticks do not click: R3 is the front screen's bottom right corner. "[right stick] Click" and "Press the right [stick]" become the R3
 * drawing, in the text's copy. The other languages' stick and trigger characters become the plain ones (drawn in white, as the buttons are).
 *
 * THE SAVE ICONS: four DXT3 pictures of the HUD (console + arrows, console crossed out, memory unit, the same crossed out), known by three words of their texels.
 *
 * `int dpl_vita_icons = 1;` (menu VITA BUTTON ICONS, key vitabtn, default 1 = this initializer; read at each layout and texture request; OFF puts the game's records
 * back). The way in: dpl_vitaicons_text.c, the eight font methods that call the layout, taken by the linker's --wrap. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#include "dpl_vitaicons_data.inc"

void xk_os_log(const char *fmt, ...) __attribute__((weak));
int dpl_vita_icons = 1;

#define VI_N      28u                                  /* the button records */
#define VI_FIRST  159u                                 /* the first one's place in the table */
#define VI_COUNT  188u                                 /* the table's records */
#define VI_PAGE2  0x11010u                             /* the second page's texels: this far before the table */
#define VI_FMT    0x08810B29u                          /* that page's header word: P8, 256 x 256, one level */
#define VI_FMT512 0x09910B29u                          /* ours: 512 x 512 */

/* the characters of the 28 records as the game has them */
static const uint16_t k_code[VI_N] = { 0x2460, 0x2461, 0x2462, 0x2463, 0x2464, 0x2465, 0x2466, 0x2467, 0x2468, 0x2469, 0x246A, 0x246B, 0x2480, 0x2481, 0x2482, 0x2483,
                                       0x2484, 0x2485, 0x2486, 0x2487, 0x2488, 0x2489, 0x248A, 0x248B, 0x248C, 0x248D, 0x248E, 0x248F };
enum { VC_L = 0x2466, VC_R = 0x2467, VC_LS = 0x246A, VC_L3 = 0x246C, VC_R3 = 0x246D, VC_RS = 0x246E };
/* ours: character, x, y, width, height, y offset (font units, second page). The records 2480..2483 (arrows) are the game's own, moved behind ours */
typedef struct { uint16_t c; uint8_t x, y, w, h, yo; } vi_cell;
static const vi_cell k_cell[15] = {
    { 0x2460, 87, 1, 20, 26, 3 },  { 0x2461, 87, 28, 20, 26, 3 }, { 0x2462, 108, 28, 20, 26, 3 }, { 0x2463, 108, 1, 20, 26, 3 },   /* cross, square, triangle, circle */
    { 0x2464, 1, 1, 42, 26, 3 },   { 0x2465, 44, 1, 42, 26, 3 },                                                                /* L2 (White), R2 (Black) */
    { 0x2466, 64, 55, 24, 20, 6 }, { 0x2467, 89, 55, 24, 20, 6 },                                                               /* L, R */
    { 0x2468, 37, 82, 35, 20, 6 }, { 0x2469, 1, 82, 35, 20, 6 },                                                                /* SELECT (Back), START */
    { 0x246A, 1, 55, 20, 26, 3 },  { 0x246B, 43, 55, 20, 26, 3 },                                                               /* left stick, pad */
    { 0x246C, 1, 28, 42, 26, 3 },  { 0x246D, 44, 28, 42, 26, 3 }, { 0x246E, 22, 55, 20, 26, 3 },                                /* L3, R3, right stick */
};

static uint32_t g_tbl;                                 /* the table our records are in (guest address), 0 none */
static uint32_t g_pages;                               /* the font's own page count, for OFF */
static uint32_t g_old[VI_N * 2u];                      /* the game's 28 records, for OFF */
static uint32_t g_new[VI_N * 2u];
static uint32_t g_font_data;                           /* the second page's Data word while our records are in */
static uint32_t g_sv_data[4];                          /* the save pictures' Data words, as last asked for */
static uint8_t *g_px;                                  /* the 512 x 512 page */
static unsigned g_puts, g_told;

static uint32_t rec1(const vi_cell *q, uint32_t code) { return code | ((uint32_t)q->w | (uint32_t)q->h << 6 | 1u << 12) << 16; }
static uint32_t rec2(const vi_cell *q) { return (uint32_t)q->x | (uint32_t)q->y << 8 | (uint32_t)q->yo << 21; }

static void vi_put(uint32_t font, uint32_t t)          /* the game's records are in the table: keep them, put ours in */
{
    const uint32_t e = t + VI_FIRST * 8u;
    for (unsigned i = 0; i < VI_N; ++i)
        if ((X_M32(e + i * 8u) & 0xFFFFu) != k_code[i]) {
            if (g_told++ < 3u && xk_os_log) xk_os_log("[vitaicons] [fail] font table %08X: record %u is %08X, not character %04X: the Xbox icons stay\n", t, VI_FIRST + i, X_M32(e + i * 8u), k_code[i]);
            return;
        }
    for (unsigned i = 0; i < VI_N * 2u; ++i) g_old[i] = X_M32(e + i * 4u);
    unsigned n = 0;
    for (unsigned i = 0; i < 15u; ++i, ++n) { g_new[n * 2u] = rec1(&k_cell[i], k_cell[i].c); g_new[n * 2u + 1u] = rec2(&k_cell[i]); }
    for (unsigned i = 12u; i < 16u; ++i, ++n) { g_new[n * 2u] = g_old[i * 2u]; g_new[n * 2u + 1u] = g_old[i * 2u + 1u]; }                 /* 2480..2483 */
    for (unsigned i = n; i < VI_N; ++i) { const vi_cell *q = &k_cell[(k_code[i] & 1u) ? 7 : 6]; g_new[i * 2u] = rec1(q, k_code[i]); g_new[i * 2u + 1u] = rec2(q); }   /* never asked for
                                                                                                                             * (vi_text): kept so that the table stays sorted */
    for (unsigned i = 0; i < VI_N * 2u; ++i) X_W32(e + i * 4u) = g_new[i];
    g_pages = X_M32(font + 0x38u);
    if (g_pages < 2u) X_W32(font + 0x38u) = 2u;        /* the 2006 font draws one page: ours is the second */
    g_tbl = t;
    __atomic_store_n(&g_font_data, (t & 0x3FFFFFFFu) - VI_PAGE2, __ATOMIC_RELEASE);
    if (g_puts++ < 20u && xk_os_log) xk_os_log("[vitaicons] font %08X, table %08X: the Vita icons are in (page %08X, the font's pages %u)\n", font, t, g_font_data, g_pages);
}

static int code_is(uint32_t p, const char *s)          /* the text at p begins with s */
{
    for (; *s; ++s, p += 2u) if (X_M16(p) != (uint8_t)*s) return 0;
    return 1;
}
static int cut_before(uint32_t a, uint32_t w, const char *s)     /* the text written so far (a .. w) ends with s, in capitals or not (s is written small) */
{
    const uint32_t n = (uint32_t)strlen(s) * 2u;
    if (w - a < n) return 0;
    for (uint32_t p = w - n; *s; ++s, p += 2u) { const uint32_t c = X_M16(p); if ((c - 'A' < 26u ? c + 32u : c) != (uint8_t)*s) return 0; }
    return 1;
}
/* the text's copy, in place (it can only get shorter) */
static void vi_text(uint32_t a, uint32_t end)
{
    static const char *const k_click[] = { "click ", "press ", "klicke ", "clic en ", "clique sur ", "appuie sur ", "clic su ", "clicca ", "premi ", "pulsa ", "presiona " };
                                                       /* a stick right after one of these is pressed, not moved (rev 2: "Click [stick] to race." came with a capital) */
    uint32_t r = a, w = a;
    int any = 0;
    for (uint32_t p = a; p < end; p += 2u) {           /* most texts have nothing for us */
        const uint32_t c = X_M16(p);
        if (!c) break;
        if ((c - 0x2460u) < 0x30u || (c == '$' && X_M16(p + 2u) == '^') || (c == 'X' && code_is(p, "Xbox"))) { any = 1; break; }
    }
    if (!any) return;
    while (r < end) {
        uint32_t c = X_M16(r);
        if (!c) break;
        r += 2u;
        if (c == '$' && X_M16(r) == '^' && (uint32_t)(X_M16(r + 2u) - 'k') < 6u) { c = 0x248Au + (X_M16(r + 2u) - 'k'); r += 4u; }   /* the texts' other spelling */
        if (c == 'X' && code_is(r, "box")) { X_W16(w) = 'V'; X_W16(w + 2u) = 'i'; X_W16(w + 4u) = 't'; X_W16(w + 6u) = 'a'; w += 8u; r += 6u; continue; }
        if (c >= 0x2484u && c <= 0x2489u) c = c & 1u ? VC_R : VC_L;
        else if (c >= 0x248Au && c <= 0x248Fu) c = c & 1u ? VC_LS : VC_RS;                        /* R G D sx dx I */
        if (c == VC_RS || c == VC_LS) {
            if (c == VC_RS && code_is(r, " Click")) { c = VC_R3; r += 12u; }                       /* the map's help line */
            else if (cut_before(a, w, "press the right ") || cut_before(a, w, "click the right ")) { c = VC_R3; w -= 20u; }   /* "the right " goes */
            else if (code_is(r, " klicken")) c = VC_R3;
            else for (unsigned i = 0; i < sizeof k_click / sizeof *k_click; ++i) if (cut_before(a, w, k_click[i])) { c = VC_R3; break; }
        }
        if (c == VC_R3 && (cut_before(a, w, "click ") || cut_before(a, w, "press "))) {        /* no stick to click here: Touch (five letters, as Click and Press; capitals as they were) */
            const uint32_t v = w - 12u;
            for (unsigned i = 0; i < 5u; ++i) { const uint32_t o = X_M16(v + i * 2u); X_W16(v + i * 2u) = (uint16_t)("touch"[i] - (o - 'A' < 26u ? 32 : 0)); }
        }
        X_W16(w) = (uint16_t)c; w += 2u;
    }
    X_W16(w) = 0;
}

void dpl_vi_layout(xctx *restrict c);                  /* the eight methods' call of 0x1D9A60 */
void dpl_vi_layout(xctx *restrict c)
{
    const uint32_t font = c->r[1], text = X_M32(c->r[4] + 4u);
    const uint32_t t = X_M32(font + 0x18u), e = t + VI_FIRST * 8u;
    if (__builtin_expect(X_M32(font + 0x20u) == VI_COUNT && t >= 0x80000000u && t < 0x84000000u && !(t & 3u), 1)) {
        const int in = X_M32(e) == rec1(&k_cell[0], 0x2460u);
        if (dpl_vita_icons) {
            if (!in) vi_put(font, t);
            else if (X_M32(font + 0x38u) < 2u) X_W32(font + 0x38u) = 2u;        /* the font object made again over the same table */
            if (g_tbl == t && text >= font + 0x3670u && text < font + 0x3970u) vi_text(text, font + 0x396Eu);
        } else if (in && g_tbl == t) {                 /* switched off: the game's records again */
            for (unsigned i = 0; i < VI_N * 2u; ++i) X_W32(e + i * 4u) = g_old[i];
            if (g_pages && g_pages < 2u) X_W32(font + 0x38u) = g_pages;
            g_tbl = 0; __atomic_store_n(&g_font_data, 0u, __ATOMIC_RELEASE);
        }
    }
    f_001D9A60(c);
}

/* THE RENDERER'S SIDE (dpl_render_vgl.c). dpl_vi_request, where a draw's texture stage is captured (the thread that records the draw): 0 = the game's own texture;
 * else 1 = the icon page, 2..5 = a save picture: *format becomes ours, *pal the page's colours (D3DCOLOR words, else NULL). dpl_vi_px, where the texture is made: the
 * texels for that answer and Data word (NULL: not ours any more) */
static const struct { uint32_t f, nf, w198, w202, w270; const uint32_t *px; } k_save[4] = {
    { 0x05610E29u, 0x06710E29u, 0x3D005FC0u, 0x22E05FC0u, 0x00005F80u, k_vi_save },     /* console + arrows   64 x 32 -> 128 x 64 */
    { 0x05610E29u, 0x06710E29u, 0x00010000u, 0x00010000u, 0x00010000u, k_vi_fail },     /* console crossed out */
    { 0x06510E29u, 0x07610E29u, 0x00000841u, 0x08411082u, 0x10A23186u, k_vi_card },     /* memory unit        32 x 64 -> 64 x 128 */
    { 0x06510E29u, 0x07610E29u, 0x08218800u, 0x08616000u, 0x1800F800u, k_vi_nocard },   /* memory unit crossed out */
};
#define VI_W410 { 0x00010000u, 0x0800F800u, 0x3186738Eu, 0x31A6E000u }
unsigned dpl_vi_request(uint32_t data, uint32_t *format, const uint32_t **pal)
{
    static const uint32_t k_w410[4] = VI_W410;
    const uint32_t f = *format;
    *pal = NULL;
    if (!dpl_vita_icons) return 0;
    if (f == VI_FMT) {
        if (data != __atomic_load_n(&g_font_data, __ATOMIC_ACQUIRE) || !data) return 0;
        if (X_M32((0x80000000u | data) + VI_PAGE2 + VI_FIRST * 8u) != rec1(&k_cell[0], 0x2460u)) return 0;    /* the level went, other things are there now */
        if (!g_px) {
            uint8_t *p = (uint8_t *)calloc(1, 512u * 512u);
            if (!p) return 0;
            memcpy(p, k_vi_page, sizeof k_vi_page);
            __atomic_store_n(&g_px, p, __ATOMIC_RELEASE);
        }
        *format = VI_FMT512; *pal = k_vi_pal;
        return 1u;
    }
    if ((f == 0x05610E29u || f == 0x06510E29u) && !(data & 127u) && data < 0x04000000u - 2048u) {
        const uint32_t a = 0x80000000u | data;
        for (unsigned i = 0; i < 4u; ++i)
            if (f == k_save[i].f && X_M32(a + 270u * 4u) == k_save[i].w270 && X_M32(a + 410u * 4u) == k_w410[i] && X_M32(a + 198u * 4u) == k_save[i].w198
                && X_M32(a + 202u * 4u) == k_save[i].w202) {
                __atomic_store_n(&g_sv_data[i], data, __ATOMIC_RELEASE);
                *format = k_save[i].nf;
                return 2u + i;
            }
    }
    return 0;
}
const void *dpl_vi_px(unsigned what, uint32_t data)
{
    if (what == 1u) return data == __atomic_load_n(&g_font_data, __ATOMIC_ACQUIRE) || !g_font_data ? __atomic_load_n(&g_px, __ATOMIC_ACQUIRE) : NULL;
    if (what >= 2u && what < 6u && data == __atomic_load_n(&g_sv_data[what - 2u], __ATOMIC_ACQUIRE)) return k_save[what - 2u].px;
    return NULL;
}
