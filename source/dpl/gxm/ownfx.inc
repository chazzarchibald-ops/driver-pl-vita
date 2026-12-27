/* ownfx.inc - gxm108 GLOW and SPEED BLUR, our own (GPU backend 2026-12-24, GPU-67, ADD96 BA445 / BA455, research/gpu_ownfx_1224). Included twice by dpl_render_vgl.c (OWN_PART 1 the records' side, 2 the render thread's).
 *
 * The game ends a frame with a chain of full-screen draws: frame -> 256 -> 256 -> over the frame (SPEED BLUR, only at speed), frame -> 128, threshold, 4 rounds of blur + add between two 128 targets -> added over the
 * frame (GLOW); then it draws its HUD. The real chain (SPEED BLUR + GLOW, dpl_glow_real) takes 2 or 3 splits of the frame and 15 more scenes. Here the chain's draws are left out, as with everything OFF (UNDRAWN TARGET
 * DRAWS), and read for what they say: that this frame has them, the blur's zooms, weights, mask and strength, the glow's strength. At the first thing the game draws after the chain (its HUD) ONE record goes in:
 *   the frame's scene ends; glow: the bright places -> 128, all rounds in one pass of 21 reads -> 128; blur: both zooms in one pass of 16 reads -> 256; frame + blur + glow -> the DISPLAY, in the copy that every
 *   frame ends with anyway; and the display stays bound: the HUD is drawn onto it, sharp, after the light, as on the Xbox. The present then has no copy left to make.
 * No split, nothing from the frame before. The display has the frame's size, format, viewport code and a depth-stencil of its own; the HUD tests no depth (ALWAYS) and brings its own stencil (the round map writes its
 * mask first). Without the record (no chain: loading, films, front end; a menu; another PICTURE mode; a render scale; both rows' parts absent) the frame ends as ever, HUD in the frame.
 * As on the Xbox the light is taken from the frame with the blur in it. One difference: 4 rounds are one fitted kernel (tests/fit.py). */
#if OWN_PART == 1
int dpl_own_glow = 0, dpl_own_blur = 1;       /* the rows GLOW and SPEED BLUR (dpl_menu.c); initializers = the rows' defaults, the blur ON since gxm109 (the user); either one ON holds dpl_glow_real at 0 there */
typedef struct {
    uint32_t on;                              /* 1 blur, 2 glow, 4 MOVIE LIGHT's picture curve (port 12-26), 8 SATURATION / NIGHT LIGHT (port 12-26) */
    float zoom[4][4];                         /* the blur's 16 reads: scale about the centre, weight, scale, weight; k0 of them in ... */
    float zoom2[4][4];                        /* ... and the other 8 */
    float mask[4], alpha;                     /* mask = min(1, 2 |uv * xy + zw|), times alpha (the game's 128 x 128 mask picture is that cone) */
    float thr[4];                             /* the threshold r g b, the gain */
    float copy, add;                          /* the first copy's reach (a part of the picture), the strength over the frame */
    float movie;                              /* port (12-26): the curve's strength, 1 by day, 0 at night */
    float sat, mid;                           /* port (12-26): SATURATION: 0 grey, 1 as it is; NIGHT LIGHT: the picture's middle, s + mid s (1 - s) */
    float r[5], w[6];                         /* the one pass: 5 rings, the centre's weight and theirs */
} own_t;
static own_t g_own;                           /* filled while the chain is recorded */
static int g_own_st;                          /* this frame: 0 no chain yet, 1 in it, 2 done with it */
static float g_own_z[2][4], g_own_zw[2][4];   /* the two zoom passes as the game set them */
static int g_own_nomovie;                     /* port (12-26), the render thread's: the curve's program did not compile: the frames go without it */
static unsigned g_own_n[4];                   /* for the 5 s line: frames laid on, with blur, with glow; frames with a chain that stayed as they were */
#define OWN_TW(i) (0x3E50D0u + (i) * 0x20Cu + 0x208u)   /* the developer table's value (dpl_menu.c DEV TABLE): 4..6 threshold, 7 gain %, 8 rounds, 9 blend %, 10 / 11 radius and its step, 13 the copy's reach */
/* n rounds as one pass (tests/fit.py; the radii as parts of the picture, at the game's radius 2 + 4 a round) */
static const struct { float r[5], w[6]; } k_own_k[4] = {
    { { 0.00200f, 0.00200f, 0.00200f, 0.00200f, 0.00200f }, { 1.000f, 1.000f, 0.000f, 0.000f, 0.000f, 0.000f } },   /* 1: sum 2.00, error 0.000 */
    { { 0.00480f, 0.00420f, 0.00600f, 0.00750f, 0.00930f }, { 1.422f, 0.745f, 0.422f, 0.870f, 0.147f, 0.394f } },   /* 2: sum 4.00, error 0.001 */
    { { 0.00800f, 0.00500f, 0.01000f, 0.01250f, 0.01100f }, { 1.676f, 1.210f, 1.708f, 0.136f, 0.679f, 2.592f } },   /* 3: sum 8.00, error 0.051 */
    { { 0.01120f, 0.00700f, 0.00980f, 0.01750f, 0.01890f }, { 2.015f, 3.961f, 3.142f, 3.008f, 0.978f, 2.897f } },   /* 4: sum 16.00, error 0.189 */
};
static void own_glow(own_t *o)                /* the table's words -> thr, copy, r, w */
{
    const int ok = X_M8(0x3E50D0u) == 'm';    /* the table is built */
    static const uint8_t ix[9] = { 4, 5, 6, 7, 8, 9, 10, 11, 13 }; static const int16_t dfl[9] = { 214, 214, 214, 100, 4, 100, 2, 4, 11 };
    float v[9];
    for (unsigned i = 0; i < 9u; ++i) { const int32_t x = ok ? (int32_t)X_M32(OWN_TW(ix[i])) : dfl[i]; v[i] = x < 0 ? 0.0f : x > 1000 ? 1000.0f : (float)x; }
    for (unsigned i = 0; i < 3u; ++i) o->thr[i] = v[i] / 255.0f;
    o->thr[3] = 0.5f * v[3] / 100.0f;
    o->copy = v[8] * 0.0005f;
    const unsigned n = v[4] < 1.0f ? 1u : v[4] > 8.0f ? 8u : (unsigned)v[4], k = n > 4u ? 3u : n - 1u;
    const float b = v[5] / 100.0f;
    float s = 0.0f, d = 0.0f, g = 1.0f, g2 = 1.0f;
    for (unsigned i = 0; i < n; ++i) { const float a = 0.001f * (v[6] + v[7] * (float)i); s += a * a; g *= 1.0f + b; if (i <= k) { const float e = 0.002f + 0.004f * (float)i; d += e * e; g2 *= 2.0f; } }
    const float rs = sqrtf(s / (float)n * (float)(k + 1u) / d), ws = (g - 1.0f) / (g2 - 1.0f);   /* 1 and 1 at the game's values */
    for (unsigned i = 0; i < 5u; ++i) o->r[i] = k_own_k[k].r[i] * rs;
    o->w[0] = 1.0f + (k_own_k[k].w[0] - 1.0f) * ws;
    for (unsigned i = 1; i < 6u; ++i) o->w[i] = k_own_k[k].w[i] * ws;
}
static void own_vsc(float (*o)[4], unsigned lo, unsigned n)
{
#if DPL_N14
    xd3d_vsc_values(&o[0][0], lo, n);
#else
    memcpy(o, &xd3d_state.vsc[lo][0], n * 16u);
#endif
}
static int own_want(void)                     /* may this frame be laid on the display? Asked once, at the chain's first draw */
{
    return dpl_skip_undrawn == 2 && !dpl_glow_real && g_fbo_on && g_native && (g_rs_class == 0 || (g_rs_class == 2 && dpl_pic_live)) && g_vw == g_tw && g_vh == g_th_rec && g_tw == DISP_W && g_th_rec == DISP_H;
}
/* a draw of the chain that is being left out: `bb` 0 into an offscreen target, 1 over the frame. Only with a row ON */
static void own_see(int bb)
{
    if (g_own_st == 2) return;
    uint32_t vs = xd3d_state.vs_program;
    if (xd3d_state.vs_addr) { const uint32_t r = xd3d_vs_resident(xd3d_state.vs_addr - 1); if (r) vs = r; }
    const dpl_vs_source *src = vs & 1u ? vs_source(X_M32((vs & ~1u) + 12)) : NULL;
    if (!src || (src->va != 0x0031A318u && src->va != 0x00319E78u)) return;
    const uint32_t h = xd3d_state.texture[0];
    const int four = src->va == 0x0031A318u, frame = h && (X_M32(h + 4) & 0x03FFFFFFu) == glr_bb_data();   /* the 4-read program; it reads the frame */
    float c[16][4];
    if (!bb) {
        const uint32_t f = g_rt ? X_M32(g_rt + 12) : 0u; const unsigned w = 1u << X_FMT_USIZE(f);
        if (!g_own_st) {                      /* the middle of the frame has 128 draws too (into the frame's alpha, overwritten at once): they never read the frame with 4 reads */
            if (!four || !frame) return;
            if (!own_want()) { g_own_st = 2; g_own_n[3]++; return; }
            g_own_st = 1; memset(&g_own, 0, sizeof g_own);
        }
        if (!four) return;
        if (w == 256u) {                      /* a zoom: 4 scales about the centre, 4 weights */
            const unsigned k = frame ? 0u : 1u;
            own_vsc(c, 96u, 16u); xd3d_ps_sync();
            for (unsigned i = 0; i < 4u; ++i) g_own_z[k][i] = c[4u * i][0];
            g_own_zw[k][0] = xd3d_state.psc[0][0]; g_own_zw[k][1] = xd3d_state.psc[8][0]; g_own_zw[k][2] = xd3d_state.psc[1][0]; g_own_zw[k][3] = xd3d_state.psc[9][0];
            g_own.on |= 4u << k;
        } else if (w == 128u && frame) g_own.on |= 16u;
        return;
    }
    if (g_own_st != 1) return;
    if (four) {                               /* the blur over the frame: the mask's place, the strength */
        own_vsc(c, 100u, 4u); xd3d_ps_sync();
        g_own.mask[0] = c[0][0]; g_own.mask[1] = c[1][1]; g_own.mask[2] = c[3][0] - 0.5f; g_own.mask[3] = c[3][1] - 0.5f;
        g_own.alpha = xd3d_state.psc[8][3]; g_own.on |= 32u;
    } else {                                  /* the light over the frame: its strength */
        own_vsc(c, 104u, 1u); g_own.add = c[0][3]; g_own.on |= 64u;
    }
}
static void exec_own(uint8_t *pl);
/* the first draw or clear of the frame after the chain, or the present: the record, if there is anything to lay on */
static void own_emit(void)
{
    g_own_st = 2;
    own_t *o = &g_own; const uint32_t s = o->on;
    o->on = (dpl_own_blur && (s & 44u) == 44u && o->alpha > 0.0f ? 1u : 0u) | (dpl_own_glow && (s & 80u) == 80u && o->add > 0.0f ? 2u : 0u);
    if (__builtin_expect(dpl_pic_live, 0)) {     /* port (12-26): in the pause menu the curve and the colours only, so the picture stays when the menu opens */
        static const float k_sat[5] = { 0.0f, 0.6f, 1.0f, 1.25f, 1.5f };
        if (g_rs_class != 0) o->on = 0;
        if (dpl_movie_live && dpl_movie_k > 0.01f) { o->on |= 4u; o->movie = dpl_movie_k < 1.0f ? dpl_movie_k : 1.0f; }
        o->sat = (unsigned)dpl_saturation < 5u ? k_sat[dpl_saturation] : 1.0f;
        o->mid = dpl_pic_live & 4 ? dpl_night_mid : 0.0f;
        if (o->sat != 1.0f || o->mid > 0.004f || o->mid < -0.004f) o->on |= 8u;   /* by day NIGHT LIGHT needs no copy */
    }
    if (!o->on) { g_own_n[3]++; return; }     /* GLOW off and below the blur's speed: the frame ends as ever */
    if (o->on & 1u)
        for (unsigned i = 0; i < 16u; ++i) { float *z = i < 8u ? &o->zoom[i >> 1][(i & 1u) * 2u] : &o->zoom2[(i - 8u) >> 1][(i & 1u) * 2u]; z[0] = g_own_z[0][i & 3u] * g_own_z[1][i >> 2]; z[1] = g_own_zw[0][i & 3u] * g_own_zw[1][i >> 2]; }
    if (o->on & 2u) own_glow(o);
    if (__builtin_expect(dpl_rain_live, 0)) rain_emit();   /* if it is not in yet: under the light, never over the HUD */
    se_cut();                                 /* no draw of the HUD joins one of the frame */
    memcpy(rq_begin((uint32_t)sizeof *o), o, sizeof *o);
    rq_commit(exec_own);
    g_own_n[0]++; g_own_n[1] += o->on & 1u; g_own_n[2] += o->on >> 1 & 1u;
}
#else
static GLuint g_own_tex[3], g_own_fbo[3];     /* 0 the bright places 128, 1 the glow 128, 2 the blur 256 */
static int g_own_bad;                         /* no targets or no shader: said once, the frames end as ever */
static GLuint g_own_prog[19]; static GLint g_own_u[19][12];   /* 0 bright, 1 rounds, 2 zoom, 3..5 the copy with 1 blur, 2 glow, 3 both, 6 bright with the blur in it; 7..10 (port 12-26) the copy with MOVIE LIGHT's curve and 0..3; 11..18 (port 12-26) with SATURATION / NIGHT LIGHT last: 11..14 without the curve, 15..18 with it */
#define OWN_COPY(on) ((on) & 8u ? 11u + ((on) & 7u) : (on) & 4u ? 7u + ((on) & 3u) : 2u + (on))
static const float *g_own_vb;                 /* the whole picture's corners: position, texture (row 0 at the top, as present_frame's) */
static const char *const k_own_un[12] = { "tex", "blr", "glw", "a", "b", "c", "d", "e", "f", "g", "h", "i" };
static int own_prog(unsigned n)
{
    static fxsh_t sh[19];                      /* port (12-26): their shaders by the compile thread: -1 not yet */
    if (g_own_prog[n]) return 1;
    if (fx_wait(&sh[n])) return -1;
    static const char vs[] = "void main(float2 pos : POSITION, float2 uv : TEXCOORD0, out float4 opos : POSITION, out float2 ouv : TEXCOORD0)\n{ opos = float4(pos, 0.5, 1.0); ouv = uv; }\n";
    static char fs[4096]; unsigned o = 0;
#define P_(...) o += (unsigned)snprintf(fs + o, sizeof fs - o, __VA_ARGS__)
    P_("float4 main(float2 uv : TEXCOORD0, uniform sampler2D tex");
    if (n == 0 || n == 6) {
        P_("%s, uniform float4 a, uniform float4 b%s) : COLOR\n{\n    float3 s = tex2D(tex, uv + float2(0.0, -a.x)).rgb + tex2D(tex, uv + float2(a.x, 0.0)).rgb + tex2D(tex, uv + float2(0.0, a.x)).rgb + tex2D(tex, uv + float2(-a.x, 0.0)).rgb;\n    s = s * 0.25;\n",
           n ? ", uniform sampler2D blr" : "", n ? ", uniform float4 c, uniform float4 d" : "");
        if (n) P_("    float2 m = uv * c.xy + c.zw;\n    s = lerp(s, tex2D(blr, uv).rgb, saturate(2.0 * length(m)) * d.x);\n");
        P_("    return float4(saturate((s - b.rgb) * b.a), 1.0);\n}\n");
    } else if (n == 1) {
        static const char *const r[5] = { "a.x", "a.y", "a.z", "a.w", "b.x" }, *const w[5] = { "b.z", "b.w", "c.x", "c.y", "c.z" };
        P_(", uniform float4 a, uniform float4 b, uniform float4 c) : COLOR\n{\n    float3 s = tex2D(tex, uv).rgb * b.y;\n");
        for (unsigned i = 0; i < 5u; ++i)
            if (i & 1u) P_("    s += (tex2D(tex, uv + float2(0.0, -%s)).rgb + tex2D(tex, uv + float2(%s, 0.0)).rgb + tex2D(tex, uv + float2(0.0, %s)).rgb + tex2D(tex, uv + float2(-%s, 0.0)).rgb) * %s;\n", r[i], r[i], r[i], r[i], w[i]);
            else P_("    s += (tex2D(tex, uv + float2(-%s, -%s)).rgb + tex2D(tex, uv + float2(%s, -%s)).rgb + tex2D(tex, uv + float2(-%s, %s)).rgb + tex2D(tex, uv + float2(%s, %s)).rgb) * %s;\n", r[i], r[i], r[i], r[i], r[i], r[i], r[i], r[i], w[i]);
        P_("    return float4(saturate(s), 1.0);\n}\n");
    } else if (n == 2) {
        for (unsigned i = 0; i < 8u; ++i) P_(", uniform float4 %s", k_own_un[3u + i]);
        P_(") : COLOR\n{\n    float2 p = uv - float2(0.5, 0.5);\n    float3 s = float3(0.0, 0.0, 0.0);\n");
        for (unsigned i = 0; i < 8u; ++i) P_("    s += tex2D(tex, p * %s.x + float2(0.5, 0.5)).rgb * %s.y + tex2D(tex, p * %s.z + float2(0.5, 0.5)).rgb * %s.w;\n", k_own_un[3u + i], k_own_un[3u + i], k_own_un[3u + i], k_own_un[3u + i]);
        P_("    return float4(saturate(s), 1.0);\n}\n");
    } else {
        const unsigned gr = n >= 11u, mv = gr ? (n - 11u) >> 2 : n >= 7u, on = gr ? (n - 11u) & 3u : mv ? n - 7u : n - 2u;
        P_("%s%s, uniform float4 a, uniform float4 b%s) : COLOR\n{\n    float3 s = tex2D(tex, uv).rgb;\n", on & 1u ? ", uniform sampler2D blr" : "", on & 2u ? ", uniform sampler2D glw" : "", gr ? ", uniform float4 c" : "");
        if (on & 1u) P_("    float2 m = uv * a.xy + a.zw;\n    s = lerp(s, tex2D(blr, uv).rgb, saturate(2.0 * length(m)) * b.x);\n");
        if (on & 2u) P_("    s += tex2D(glw, uv).rgb * b.y;\n");
        if (mv)          /* the curve fitted to the movies' frames (research/port_movielight_1226/mock.py): more colour, a soft contrast, the brightest parts to a warm white, the dark ones a little warm */
            P_("    s = saturate(s);\n"
               "    float3 mc = saturate(s * 1.18 - dot(s, float3(0.299, 0.587, 0.114)) * 0.18);\n"
               "    mc = (((mc * 3.2633 - 7.9674) * mc + 5.9115) * mc - 0.1303) * mc;\n"
               "    float ml = dot(mc, float3(0.299, 0.587, 0.114));\n"
               "    mc = lerp(mc, ml * float3(1.0, 0.995, 0.945), saturate((ml - 0.75) * 3.7) * 0.55) + float3(0.018, 0.010, 0.004) * (1.0 - ml);\n"
               "    s = lerp(s, mc, b.z);\n");
        if (gr)          /* port (12-26) SATURATION, then NIGHT LIGHT's middle: black and white stay where they are */
            P_("    s = saturate(s);\n"
               "    float gl = dot(s, float3(0.299, 0.587, 0.114));\n"
               "    s = saturate(lerp(float3(gl, gl, gl), s, c.x));\n"
               "    s = s + s * (float3(1.0, 1.0, 1.0) - s) * c.y;\n");
        P_("    return float4(saturate(s), 1.0);\n}\n");
    }
#undef P_
    if (o < sizeof fs && !fx_shaders(&sh[n], vs, fs, "GLOW / SPEED BLUR")) return -1;
    const GLuint v = o < sizeof fs ? compile(GL_CG_VERTEX_SHADER_EXT, vs, "own glow vs") : 0u, f = v ? compile(GL_CG_FRAGMENT_SHADER_EXT, fs, "own glow fs") : 0u;
    if (!v || !f) { RLOG("[fail] GLOW / SPEED BLUR (gxm108): shader %u did not compile\n", n); return 0; }
    const GLuint p = glCreateProgram();
    glAttachShader(p, v); glAttachShader(p, f);
    glBindAttribLocation(p, 0, "pos"); glBindAttribLocation(p, 1, "uv");
    glLinkProgram(p);
    for (unsigned i = 0; i < 12u; ++i) g_own_u[n][i] = glGetUniformLocation(p, k_own_un[i]);
    g_own_prog[n] = p;
    return 1;
}
static int own_make(uint32_t on)
{
    if (g_own_bad) return 0;
    if (!g_own_vb) {
        static int flip = -1;                 /* as present_frame */
        if (flip < 0) { const char *e = getenv("DPL_FBO_FLIP"); flip = !(e && atoi(e) == 0); }
        const float t = flip ? 0.0f : 1.0f, v[16] = { -1, -1, 0, 1.0f - t,   1, -1, 1, 1.0f - t,   -1, 1, 0, t,   1, 1, 1, t };
        float *q = (float *)gpu_alloc(sizeof v);
        if (q) memcpy(q, v, sizeof v);
        g_own_vb = q;
        for (unsigned i = 0; i < 3u; ++i) {
            const int n = i == 2u ? 256 : 128;
            glGenTextures(1, &g_own_tex[i]);
            glBindTexture(GL_TEXTURE_2D, g_own_tex[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, n, n, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            const int mem = vglGetTexDataPointer(GL_TEXTURE_2D) != NULL;
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glGenFramebuffers(1, &g_own_fbo[i]);
            if (!q || !mem || !g_own_tex[i] || !g_own_fbo[i]) {
                g_own_bad = 1; RLOG("[fail] GLOW / SPEED BLUR (gxm108): no memory or name for target %u (%dx%d): the frames stay without\n", i, n, n); glBindFramebuffer(GL_FRAMEBUFFER, g_fbo); gs_invalidate(); return 0;
            }
            glBindFramebuffer(GL_FRAMEBUFFER, g_own_fbo[i]);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_own_tex[i], 0);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
        RLOG("GLOW / SPEED BLUR (gxm108): two 128x128 and one 256x256 target made\n");
    }
    const int r0 = on & 2u ? own_prog(on & 1u ? 6u : 0u) : 1, r1 = on & 2u ? own_prog(1u) : 1, r2 = on & 1u ? own_prog(2u) : 1, r3 = own_prog(OWN_COPY(on));   /* port: all asked for at once */
    if (!r3 && (on & 12u)) { g_own_nomovie = 1; glBindFramebuffer(GL_FRAMEBUFFER, g_fbo); gs_invalidate(); return 0; }   /* the next frames without the curve */
    if (!r0 || !r1 || !r2 || !r3) { g_own_bad = 1; glBindFramebuffer(GL_FRAMEBUFFER, g_fbo); gs_invalidate(); return 0; }
    if (r0 < 0 || r1 < 0 || r2 < 0 || r3 < 0) { glBindFramebuffer(GL_FRAMEBUFFER, g_fbo); gs_invalidate(); return 0; }   /* the frame without, as today's when it is off */
    return 1;
}
static void own_quad(void)
{
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo_attr[0]);
    vglBufferData(GL_ARRAY_BUFFER, g_own_vb);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (const void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (const void *)8);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}
static void own_pass(unsigned fb, int w, int h, unsigned prog, GLuint tex)
{
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glViewport(0, 0, w, h);
    glUseProgram(g_own_prog[prog]);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    if (g_own_u[prog][0] >= 0) glUniform1i(g_own_u[prog][0], 0);
}
static void own_state(void)                   /* what present_frame sets */
{
    sc_off(); glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
}
#define OWN_U4(p_, i_, a_, b_, c_, d_) do { if (g_own_u[p_][i_] >= 0) glUniform4f(g_own_u[p_][i_], a_, b_, c_, d_); } while (0)
static void exec_own(uint8_t *pl)
{
    own_t *o = (own_t *)pl;                   /* (the record's own copy) */
    if (__builtin_expect(g_own_nomovie, 0) && !(o->on &= 3u)) return;
    if (!g_fbo_on || g_rt_cur || g_own_done) return;
    glActiveTexture(GL_TEXTURE0);
    if (!own_make(o->on)) {                   /* the HUD goes into the frame and the present copies it, as ever */
        if (!(o->on & 12u) || !(o->on & 3u)) return;
        o->on &= 12u;                         /* port (12-26): a copy with the blur is still compiling: the colours do not wait for it */
        if (!own_make(o->on)) return;
    }
    if (__builtin_expect(g_wet_drawn != 0u, 0)) { static const uint32_t whole[4]; wet_copy(whole); g_wet_n += g_wet_drawn; g_wet_drawn = g_wet_olds = 0u; }   /* here: a later copy would split the display's scene */
    if (__builtin_expect(g_env_drawn != 0u, 0)) { static const uint32_t whole[4]; env_copy(whole); g_env_n += g_env_drawn; g_env_drawn = 0u; }   /* port (12-26) CAR REFLECTIONS: the same */
    own_state();
    glBindTexture(GL_TEXTURE_2D, g_fbo_tex);
    if (g_glr_fbo_sampled) {                  /* as present_frame: a real chain draw had set its sampler */
        SceGxmTexture *gx_ = vglGetGxmTexture(GL_TEXTURE_2D);
        if (gx_) {
            sceGxmTextureSetMinFilter(gx_, SCE_GXM_TEXTURE_FILTER_LINEAR); sceGxmTextureSetMagFilter(gx_, SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetUAddrMode(gx_, SCE_GXM_TEXTURE_ADDR_CLAMP); sceGxmTextureSetVAddrMode(gx_, SCE_GXM_TEXTURE_ADDR_CLAMP);
        }
        g_glr_fbo_sampled = 0;
    }
    if (o->on & 1u) {
        own_pass(g_own_fbo[2], 256, 256, 2u, g_fbo_tex);
        for (unsigned i = 0; i < 8u; ++i) { const float *z = i < 4u ? o->zoom[i] : o->zoom2[i - 4u]; OWN_U4(2u, 3u + i, z[0], z[1], z[2], z[3]); }
        own_quad();
    }
    if (o->on & 2u) {
        const unsigned b = o->on & 1u ? 6u : 0u;
        own_pass(g_own_fbo[0], 128, 128, b, g_fbo_tex);
        OWN_U4(b, 3, o->copy, 0.0f, 0.0f, 0.0f); OWN_U4(b, 4, o->thr[0], o->thr[1], o->thr[2], o->thr[3]);
        if (b) {
            glActiveTexture(GL_TEXTURE0 + 1); glBindTexture(GL_TEXTURE_2D, g_own_tex[2]); if (g_own_u[b][1] >= 0) glUniform1i(g_own_u[b][1], 1);
            glActiveTexture(GL_TEXTURE0);
            OWN_U4(b, 5, o->mask[0], o->mask[1], o->mask[2], o->mask[3]); OWN_U4(b, 6, o->alpha, 0.0f, 0.0f, 0.0f);
        }
        own_quad();
        own_pass(g_own_fbo[1], 128, 128, 1u, g_own_tex[0]);
        const float q2 = 1.41421356f;         /* rings 1 and 3 on the axes, as far out as a corner */
        OWN_U4(1u, 3, o->r[0], o->r[1] * q2, o->r[2], o->r[3] * q2); OWN_U4(1u, 4, o->r[4], o->w[0], o->w[1] * 0.25f, o->w[2] * 0.25f); OWN_U4(1u, 5, o->w[3] * 0.25f, o->w[4] * 0.25f, o->w[5] * 0.25f, 0.0f);
        own_quad();
    }
    const unsigned p = OWN_COPY(o->on);
    own_pass(0u, DISP_W, DISP_H, p, g_fbo_tex);
    glDepthMask(GL_TRUE); glStencilMask(0xFF); glClearColor(0.0f, 0.0f, 0.0f, 1.0f); glClearDepthf(1.0f); glClearStencil(0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);   /* the display's own, for the HUD: far, and no map mask */
    if (o->on & 1u) { glActiveTexture(GL_TEXTURE0 + 1); glBindTexture(GL_TEXTURE_2D, g_own_tex[2]); if (g_own_u[p][1] >= 0) glUniform1i(g_own_u[p][1], 1); }
    if (o->on & 2u) { glActiveTexture(GL_TEXTURE0 + 2); glBindTexture(GL_TEXTURE_2D, g_own_tex[1]); if (g_own_u[p][2] >= 0) glUniform1i(g_own_u[p][2], 2); }
    glActiveTexture(GL_TEXTURE0);
    OWN_U4(p, 3, o->mask[0], o->mask[1], o->mask[2], o->mask[3]); OWN_U4(p, 4, o->alpha, o->add, o->movie, 0.0f);
    if (o->on & 8u) OWN_U4(p, 5, o->sat, o->mid, 0.0f, 0.0f);
    own_quad();
    gs_invalidate();                          /* the HUD's draws send their own state, onto the display */
    g_own_done = 1;
}
static void own_shown(void)                   /* the present, in place of present_frame's copy: the display as that leaves it, for the port's text */
{
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    own_state();
    glViewport(0, 0, DISP_W, DISP_H);
    glActiveTexture(GL_TEXTURE0);
}
#endif
#undef OWN_PART
