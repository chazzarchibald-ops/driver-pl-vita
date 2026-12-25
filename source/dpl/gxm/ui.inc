/* ui.inc - the pre-boot screens' UI (the GPU-backend session, gxm14; included by dpl_render_vgl.c after the picture
 * player). dpl_menu.h's dpl_ui_item: rects, outlines, and text in the game's menu font (the user's own FONT.BNK,
 * extracted by dev tools' proto_media.py font: decomp/results/devtools_media/devtools_media2.txt section 2) or the
 * port's 8 px one. The game's layout (0x1D9A60): position = pen - kerning(previous, current) between two letters
 * A-Z / a-z; the glyph's w x h texels drawn at (position + xoff, line top + yoff); pen = position + w + xoff; a space
 * advances 8, a line 28. One program, tex * colour (the 8 px atlas is white with an alpha mask, the font pages white
 * with a dark outline); quads batched by texture, in item order. */
#define UI_MAXQ TXT_MAXQ
typedef struct { uint16_t code; uint8_t page, x, y, w, h; int8_t xoff, yoff; } ui_glyph_t;
static ui_glyph_t g_ui_gl[256];
static unsigned g_ui_ngl;
static int8_t g_ui_kern[52 * 52];
static uint8_t *g_ui_page_px[2];             /* the pages as loaded, until the textures are made from them */
static GLuint g_ui_page[2], g_ui_prog;
static GLint g_ui_u = -1;
static int g_ui_font_ok;
static float *g_ui_vb, *g_ui_q;
static unsigned g_ui_n;
static struct { GLuint tex; unsigned first, n; } g_ui_b[192];   /* port (12-24): was 64; the media player's list needs about 70 */
static unsigned g_ui_nb;
static float g_ui_col[4];
#include "ui_icons.inc"                      /* port (12-24): our button pictures (kind 3) */
static GLuint g_uii_tex;
int dpl_render_ui_icon_size(int icon, int *w, int *h)
{
    if (icon < 0 || icon >= DPL_UII_N) return 0;
    *w = k_uii[icon].w; *h = k_uii[icon].h;
    return 1;
}

static uint8_t *ui_file(const char *dir, const char *name, uint32_t *bytes)
{
    char path[160];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) { RLOG("[fail] font: %s not found (0x%08X)\n", path, (unsigned)fd); return NULL; }
    const SceOff n = sceIoLseek(fd, 0, SCE_SEEK_END);
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    uint8_t *b = n > 0 && n < (4 << 20) ? (uint8_t *)malloc((size_t)n + 1u) : NULL;
    if (!b || sceIoRead(fd, b, (SceSize)n) != (int)n) { RLOG("[fail] font: %s not read\n", path); free(b); sceIoClose(fd); return NULL; }
    sceIoClose(fd);
    b[n] = 0;
    *bytes = (uint32_t)n;
    return b;
}
static void ui_font_make_rt(void *unused)
{
    (void)unused;
    for (int i = 0; i < 2; ++i) {
        if (!g_ui_page[i]) glGenTextures(1, &g_ui_page[i]);
        glBindTexture(GL_TEXTURE_2D, g_ui_page[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, g_ui_page_px[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
}
int dpl_render_font_load(const char *dir)
{
    uint32_t nb[4] = { 0 };
    uint8_t *p0 = ui_file(dir, "font_page0.rgba", &nb[0]), *p1 = ui_file(dir, "font_page1.rgba", &nb[1]);
    uint8_t *gt = ui_file(dir, "font_glyphs.tsv", &nb[2]), *kt = ui_file(dir, "font_kerning.tsv", &nb[3]);
    int ok = p0 && p1 && gt && kt && nb[0] == 256u * 256u * 4u && nb[1] == 256u * 256u * 4u;
    unsigned ng = 0, nk = 0;
    if (ok) {
        /* glyphs: char (UTF-8), code, page, x, y, w, h, xoff, yoff, advance, flag; after a header line */
        char *line = strchr((char *)gt, '\n');
        while (line && *++line && ng < 256u) {
            char *q = strchr(line, '\t');
            if (!q) break;
            long v[10];
            ++q;
            for (int k = 0; k < 10; ++k) { v[k] = strtol(q, &q, 0); if (*q == '\t') ++q; }
            if (v[0] > 0 && v[0] < 0x10000 && v[1] >= 0 && v[1] < 2) {
                ui_glyph_t *g = &g_ui_gl[ng++];
                g->code = (uint16_t)v[0]; g->page = (uint8_t)v[1]; g->x = (uint8_t)v[2]; g->y = (uint8_t)v[3];
                g->w = (uint8_t)v[4]; g->h = (uint8_t)v[5]; g->xoff = (int8_t)v[6]; g->yoff = (int8_t)v[7];
            }
            line = strchr(line, '\n');
        }
        for (unsigned i = 1; i < ng; ++i)             /* by code, for the binary search (the file is sorted already) */
            for (unsigned j = i; j > 0 && g_ui_gl[j - 1].code > g_ui_gl[j].code; --j) { ui_glyph_t t = g_ui_gl[j]; g_ui_gl[j] = g_ui_gl[j - 1]; g_ui_gl[j - 1] = t; }
        /* kerning: 52 rows of the letter and 52 values (previous x current), after a header line */
        char *row = strchr((char *)kt, '\n');
        while (row && *++row && nk < 52u * 52u) {
            char *q = strchr(row, '\t');
            if (!q) break;
            for (int k = 0; k < 52 && nk < 52u * 52u; ++k) g_ui_kern[nk++] = (int8_t)strtol(q + 1, &q, 10);
            row = strchr(row, '\n');
        }
        ok = ng >= 90u && nk == 52u * 52u;
    }
    free(gt); free(kt);
    if (!ok) {
        RLOG("[fail] font: %s: %u glyphs, %u kerning values - the game's font not loaded\n", dir, ng, nk);
        free(p0); free(p1);
        return -1;
    }
    g_ui_page_px[0] = p0; g_ui_page_px[1] = p1;
    g_ui_ngl = ng;
    if (g_on) rq_call(ui_font_make_rt, NULL);
    else ui_font_make_rt(NULL);
    free(p0); free(p1);                       /* gxm22: glTexImage2D copied them: 512 KB of heap back */
    g_ui_page_px[0] = g_ui_page_px[1] = NULL;
    g_ui_font_ok = 1;
    RLOG("font: the game's menu font from %s (%u glyphs)\n", dir, ng);
    return 0;
}

static const ui_glyph_t *ui_glyph(unsigned code)
{
    unsigned lo = 0, hi = g_ui_ngl;
    while (lo < hi) { unsigned m = (lo + hi) / 2; if (g_ui_gl[m].code < code) lo = m + 1; else hi = m; }
    return lo < g_ui_ngl && g_ui_gl[lo].code == code ? &g_ui_gl[lo] : NULL;
}
static int ui_letter(unsigned c) { return c >= 'A' && c <= 'Z' ? (int)(c - 'A') : c >= 'a' && c <= 'z' ? 26 + (int)(c - 'a') : -1; }
/* the escapes 1..6: the Xbox pad's A B X Y (as cross circle square triangle), then start and back (the font's glyph
 * sheet: 0x2460 A, 0x2461 X, 0x2462 Y, 0x2463 B, 0x2468 / 0x2469 the two arrows) */
static const uint16_t k_ui_icon[7] = { 0, 0x2460, 0x2463, 0x2461, 0x2462, 0x2469, 0x2468 };
/* the game font's layout: each glyph's quad to fn (NULL: measuring only); returns the widest line's width */
static float ui_layout(const char *text, float x, float y, float sc, void (*fn)(const ui_glyph_t *, float, float, float, int))
{
    float pen = x, top = y, wmax = 0;
    int prev = -1;
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
        const unsigned c = *p;
        if (c == '\n') { if (pen - x > wmax) wmax = pen - x; pen = x; top += 28.0f * sc; prev = -1; continue; }
        if (c == ' ') { pen += 8.0f * sc; prev = -1; continue; }
        const int icon = c >= 1 && c <= 6;
        const ui_glyph_t *g = ui_glyph(icon ? k_ui_icon[c] : c);
        if (!g) g = ui_glyph('?');
        if (!g) continue;
        const int cur = ui_letter(c);
        const float pos = pen - (prev >= 0 && cur >= 0 ? (float)g_ui_kern[prev * 52 + cur] * sc : 0.0f);
        if (fn) fn(g, pos + (float)g->xoff * sc, top + (float)g->yoff * sc, sc, icon);
        pen = pos + (float)(g->w + g->xoff) * sc;
        prev = cur;
    }
    return pen - x > wmax ? pen - x : wmax;
}
int dpl_render_text_width(const char *text, int font, float scale)
{
    if (!text) return 0;
    if (scale <= 0.0f) scale = 1.0f;
    if (font == 1 && g_ui_font_ok) return (int)(ui_layout(text, 0, 0, scale, NULL) + 0.5f);
    unsigned n = 0, wmax = 0;
    for (const char *p = text; ; ++p) {
        if (!*p || *p == '\n') { if (n > wmax) wmax = n; n = 0; if (!*p) break; }
        else n++;
    }
    return (int)((float)wmax * 8.0f * scale + 0.5f);
}

/* a quad in screen pixels (y down) into the frame's batch for its texture */
static void ui_quad(GLuint tex, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, const float *c)
{
    if (g_ui_n >= UI_MAXQ) return;
    if (!g_ui_nb || g_ui_b[g_ui_nb - 1].tex != tex) {
        if (g_ui_nb == sizeof g_ui_b / sizeof g_ui_b[0]) return;
        g_ui_b[g_ui_nb].tex = tex; g_ui_b[g_ui_nb].first = g_ui_n; g_ui_b[g_ui_nb].n = 0; g_ui_nb++;
    }
    const float X0 = x0 / (DISP_W / 2.0f) - 1.0f, X1 = x1 / (DISP_W / 2.0f) - 1.0f;
    const float Y0 = 1.0f - y0 / (DISP_H / 2.0f), Y1 = 1.0f - y1 / (DISP_H / 2.0f);
    const float vx[4][4] = { { X0, Y0, u0, v0 }, { X1, Y0, u1, v0 }, { X0, Y1, u0, v1 }, { X1, Y1, u1, v1 } };
    float *o = g_ui_q + (size_t)g_ui_n * 32u;
    for (int k = 0; k < 4; ++k, o += 8) { memcpy(o, vx[k], 16); memcpy(o + 4, c, 16); }
    g_ui_n++; g_ui_b[g_ui_nb - 1].n++;
}
static void ui_solid(float x0, float y0, float x1, float y1, const float *c)   /* the 8 px atlas' solid glyph (95) */
{
    const float u = (float)(95 % 16) * 8.0f / 128.0f + 4.0f / 128.0f, v = (float)(95 / 16) * 8.0f / 64.0f + 4.0f / 64.0f;
    ui_quad(g_txt_tex, x0, y0, x1, y1, u, v, u, v, c);
}
static void ui_put_glyph(const ui_glyph_t *g, float x, float y, float sc, int icon)
{
    static const float white[4] = { 1, 1, 1, 1 };
    ui_quad(g_ui_page[g->page & 1], x, y, x + (float)g->w * sc, y + (float)g->h * sc, (float)g->x / 256.0f, (float)g->y / 256.0f,
            (float)(g->x + g->w) / 256.0f, (float)(g->y + g->h) / 256.0f, icon ? white : g_ui_col);
}
static void ui_text8(const char *text, float x0, float y0, float sc, const float *c)   /* the port's 8 px font */
{
    const float s = 8.0f * sc;
    float x = x0, y = y0;
    for (const char *p = text; *p; ++p) {
        int ch = (unsigned char)*p;
        if (ch == '\n') { x = x0; y += s + 2.0f * sc; continue; }
        if (ch >= 'a' && ch <= 'z') ch -= 32;
        if (ch > 32 && ch < 127) {
            const int g = ch - 32;
            const float u = (float)(g % 16) * 8.0f / 128.0f, v = (float)(g / 16) * 8.0f / 64.0f;
            ui_quad(g_txt_tex, x, y, x + s, y + s, u, v, u + 8.0f / 128.0f, v + 8.0f / 64.0f, c);
        }
        x += s;
    }
}
static int ui_init(void)
{
    if (g_ui_prog) return 1;
    if (!text_init()) return 0;
    static const char vs[] =
        "void main(float2 pos : POSITION, float2 uv : TEXCOORD0, float4 col : COLOR, out float4 opos : POSITION,\n"
        "          out float2 ouv : TEXCOORD0, out float4 ocol : COLOR)\n"
        "{ opos = float4(pos, 0.5, 1.0); ouv = uv; ocol = col; }\n";
    static const char fs[] =
        "float4 main(float2 uv : TEXCOORD0, float4 col : COLOR, uniform sampler2D tex) : COLOR { return tex2D(tex, uv) * col; }\n";
    GLuint v = compile(GL_CG_VERTEX_SHADER_EXT, vs, "ui vs"), f = compile(GL_CG_FRAGMENT_SHADER_EXT, fs, "ui fs");
    g_ui_vb = g_txt_vb;                                        /* r392: the text's 3 frames of quads, same layout (the in-game menu: no second 1 MB from vitaGL's RAM) */
    if (!v || !f || !g_ui_vb) { RLOG("[fail] ui: shaders or vertex memory\n"); return 0; }
    g_ui_prog = glCreateProgram();
    glAttachShader(g_ui_prog, v); glAttachShader(g_ui_prog, f);
    glBindAttribLocation(g_ui_prog, 0, "pos"); glBindAttribLocation(g_ui_prog, 1, "uv"); glBindAttribLocation(g_ui_prog, 2, "col");
    glLinkProgram(g_ui_prog);
    g_ui_u = glGetUniformLocation(g_ui_prog, "tex");
    glGenTextures(1, &g_uii_tex);                              /* port (12-24): the button pictures, one texel a pixel */
    glBindTexture(GL_TEXTURE_2D, g_uii_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, UII_W, UII_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, k_uii_px);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return 1;
}
static void ui_items(const dpl_ui_item *it, unsigned n)
{
    if (!n || !ui_init()) return;
    g_ui_q = g_ui_vb + (size_t)(g_txt_slot++ % 3u) * UI_MAXQ * 32u;
    g_ui_n = 0; g_ui_nb = 0;
    for (unsigned i = 0; i < n; ++i) {
        const dpl_ui_item *t = &it[i];
        const float c[4] = { (float)(t->rgba >> 24) / 255.0f, (float)((t->rgba >> 16) & 0xFF) / 255.0f,
                             (float)((t->rgba >> 8) & 0xFF) / 255.0f, (float)(t->rgba & 0xFF) / 255.0f };
        const float x0 = t->x, y0 = t->y, x1 = (float)(t->x + t->w), y1 = (float)(t->y + t->h);
        if (t->kind == 0) ui_solid(x0, y0, x1, y1, c);
        else if (t->kind == 1) {
            const float lw = t->scale > 0.0f ? t->scale : 1.0f;
            ui_solid(x0, y0, x1, y0 + lw, c); ui_solid(x0, y1 - lw, x1, y1, c);
            ui_solid(x0, y0 + lw, x0 + lw, y1 - lw, c); ui_solid(x1 - lw, y0 + lw, x1, y1 - lw, c);
        } else if (t->kind == 2 && t->text) {
            const float sc = t->scale > 0.0f ? t->scale : 1.0f;
            if (t->font == 1 && g_ui_font_ok) { memcpy(g_ui_col, c, sizeof g_ui_col); ui_layout(t->text, x0, y0, sc, ui_put_glyph); }
            else ui_text8(t->text, x0, y0, sc, c);
        } else if (t->kind == 3 && (unsigned)t->w < DPL_UII_N) {   /* port (12-24): a button picture */
            static const float white[4] = { 1, 1, 1, 1 };
            const float sc = t->scale > 0.0f ? t->scale : 1.0f, w = (float)k_uii[t->w].w, h = (float)k_uii[t->w].h, u = (float)k_uii[t->w].x, v = (float)k_uii[t->w].y;
            ui_quad(g_uii_tex, x0, y0, x0 + w * sc, y0 + h * sc, u / (float)UII_W, v / (float)UII_H, (u + w) / (float)UII_W, (v + h) / (float)UII_H, white);
        }
    }
    if (!g_ui_n) return;
    sc_off(); glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND); glBlendEquation(GL_FUNC_ADD); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, DISP_W, DISP_H);
    glUseProgram(g_ui_prog);
    glActiveTexture(GL_TEXTURE0);
    if (g_ui_u >= 0) glUniform1i(g_ui_u, 0);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo_attr[0]);
    vglBufferData(GL_ARRAY_BUFFER, g_ui_q);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 32, (const void *)0);
    glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 32, (const void *)8);
    glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, 32, (const void *)16);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    for (unsigned b = 0; b < g_ui_nb; ++b) {
        glBindTexture(GL_TEXTURE_2D, g_ui_b[b].tex);
        glDrawElements(GL_TRIANGLES, (GLsizei)(g_ui_b[b].n * 6u), GL_UNSIGNED_SHORT, g_txt_ib + g_ui_b[b].first * 6u);
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glDisableVertexAttribArray(2);
    glDisable(GL_BLEND);
}
typedef struct { const dpl_ui_item *it; unsigned n; pic_show_t pic; } ui_show_t;
static void ui_show_rt(void *arg)
{
    const ui_show_t *m = (const ui_show_t *)arg;
    pic_begin();
    if (m->pic.yuy2) pic_draw(&m->pic);
    ui_items(m->it, m->n);
    pic_end();
}
/* main thread, before the game runs (as dpl_render_picture_show): paced by the display */
void dpl_render_ui_show(const dpl_ui_item *items, unsigned n, const uint8_t *yuy2, int w, int h, int pitch)
{
    if (!g_on) { sceKernelDelayThread(16000); return; }
    ui_show_t m = { items, n, { yuy2, w, h, pitch, NULL, 0 } };
    rq_call(ui_show_rt, &m);
}
