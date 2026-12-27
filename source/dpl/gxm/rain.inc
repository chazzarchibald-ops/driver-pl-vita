/* gxm/rain.inc (GPU backend 12-23, gxm97 WET GROUND + RAIN, GPU-50, research/gpu_wetrain_1223r2; the user's ask of 12-23). Included three times by dpl_render_vgl.c,
 * RAIN_PART 1 (which draws: the recording thread), 2 (the shader texts), 3 (the render thread: the camera, the copy's angle table, the cloud picture, the streaks).
 *
 * WHICH DRAWS. The material's 5th byte says what a surface is: 12h ground, 16h the sky's dome (and the sun / moon sprite, off in rain). Ground with a gloss mask
 * ((mat[0] & 7Fh) == 2, mat[1] == 1) = road; ground without one (mat[1] == 0) = pavements, lots, kerbs - and grass, sand, dirt, which stay dry: the texture's mean
 * colour decides once per texture (wet_grey), not per draw.
 * KEY BITS (`at`, compared by DRAW SERIES / DRAW MERGE as zbit): WET_BIT 800h; WET_PLAIN 1000h no gloss mask, a constant one; WET_OLD 2000h R479's program;
 * The D3D fog mode is in the key too (gxm96, bits 16-17). WET_PRJ 4000h (gxm99, the test row's third value): the projected read as tex2Dproj with a float3.
 * WET_SNOW 8000h (gxm100, WEATHER = SNOW, GPU-56): the same draws, and the grass, sand and dirt too, with snow on them: no copy, no mirrored picture; texture 1 is the clouds, as a pattern.
 * THE CHEAP WET PROGRAM. For a camera without roll, (eye height) / (view depth) of a mirrored ray depends only on the row of the picture it hits. So the angle
 * factor, the fade at the top, the strength and the second, higher sample are done once in the small copy (wet_copy), and the road reads one projected sample. */
#if RAIN_PART == 1
#define WET_PLAIN 0x1000u
#define WET_OLD   0x2000u
#define WET_PRJ   0x4000u
#define WET_SNOW  0x8000u
#define WET_DEEP  WET_PRJ                /* gxm101: beside WET_SNOW only: the levels 2 to 4, whose program reads the level; without it 1 LIGHT's shorter one */
#define WET_KEYS  (WET_BIT | WET_PLAIN | WET_OLD | WET_PRJ | WET_SNOW)
#define WET_SKY_VA 0x00314FE0u
#define WET_MOVIE (WET_BIT | WET_PLAIN)  /* port (12-26), on the dome only: MOVIE LIGHT's sky (the overcast one is WET_BIT alone); on the ground the same bits are wet pavement, as before */
static int g_rain_seen, g_rain_done;     /* the recording side, this frame: the sky or wet ground was recorded; the streaks' record is in */
static float g_rain_scroll;              /* the clouds' drift, for this frame's sky record */
static unsigned g_rain_k[4];             /* for the 5 s line: pavement drawn wet, ground left dry by its colour, sky, streak records */
/* a DXT texture's mean colour, 32 blocks' two end colours: grey (chroma < 48 / 256) = paved. Kept by address and format, looked at again every 512 frames
 * (the city streams). Survey: 58 ground textures, paved 6..47, sand 48, grass, dirt and painted kerbs above */
static int wet_grey(void)
{
    static struct { uint32_t data, fmt, frame; int v; } tab[128];
    const uint32_t h = xd3d_state.texture[0];
    if (h < 0x80000000u) return 0;
    const uint32_t data = X_M32(h + 4u), fmt = X_M32(h + 12u), f = X_FMT_FORMAT(fmt);
    const unsigned k = (data ^ data >> 9 ^ fmt >> 20) >> 7 & 127u;
    if (tab[k].v && tab[k].data == data && tab[k].fmt == fmt && g_frame - tab[k].frame < 512u) return tab[k].v == 2;
    int v = 1;
    if (f == 0x0Cu || f == 0x0Eu || f == 0x0Fu) {
        const unsigned u = X_FMT_USIZE(fmt), w = X_FMT_VSIZE(fmt), lb = (u > 2u ? u - 2u : 0u) + (w > 2u ? w - 2u : 0u), bs = f == 0x0Cu ? 8u : 16u;
        uint32_t s[3] = { 0, 0, 0 };
        for (uint32_t i = 0; i < 32u; ++i) {
            const uint32_t b = lb ? (i * 2654435761u + 0x9E37u) >> (32u - lb) : 0u, c = X_M32((0x80000000u | data) + b * bs + bs - 8u);
            for (unsigned j = 0; j < 32u; j += 16u) { s[0] += (c >> j >> 11 & 31u) << 3; s[1] += (c >> j >> 5 & 63u) << 2; s[2] += (c >> j & 31u) << 3; }
        }
        const uint32_t mx = s[0] > s[1] ? (s[0] > s[2] ? s[0] : s[2]) : (s[1] > s[2] ? s[1] : s[2]);
        const uint32_t mn = s[0] < s[1] ? (s[0] < s[2] ? s[0] : s[2]) : (s[1] < s[2] ? s[1] : s[2]);
        if ((mx - mn) * 256u < 48u * mx) v = 2;
    }
    tab[k].data = data; tab[k].fmt = fmt; tab[k].frame = g_frame; tab[k].v = v;
    return v == 2;
}
/* the key bits of a draw whose material DrawRun handed over (wet_key: a row is ON) */
static __attribute__((noinline)) uint32_t wet_class(uint32_t mat, uint32_t vs_va, uint32_t def)
{
    const int rain = dpl_rain_live, snow = rain == 2, lv = rain ? 2 : dpl_road_refl;   /* gxm100: 1 rain, 2 snow */
    if (__builtin_expect(dpl_movie_live, 0) && !rain && vs_va == WET_SKY_VA) {   /* port (12-26): no wet ground, no streaks (g_rain_seen stays 0); with rain or snow their overcast sky */
        if (def != 0x00312A20u || !(dpl_movie_k > 0.0f) || !g_fbo_on || xd3d_offscreen_rt || (X_M32(mat + 4u) & 0xFFu) != 0x16u) return 0u;
        g_rain_k[2]++;
        return WET_MOVIE;
    }
    if (!lv || !g_fbo_on || xd3d_offscreen_rt) return 0u;
    if (g_rs_class != 0 && !(rain && g_rs_class == 2)) return 0u;
    const uint32_t w0 = X_M32(mat), kind = X_M32(mat + 4u) & 0xFFu;
    if (kind == 0x16u) {
        if (!rain || vs_va != WET_SKY_VA || def != 0x00312A20u) return 0u;
        g_rain_seen = 1; g_rain_k[2]++;
        return WET_BIT;
    }
    const int gloss = (w0 & 0xFF7Fu) == 0x0102u, plain = !(w0 & 0xFF00u), night = vs_va == 0x00316B88u && def == 0x003130B0u;
    if (night && gloss && kind != 0x12u) { g_wet_k[kind == 0x02u ? 1 : kind == 0x0Au ? 2 : 3]++; if (kind != 0x02u && kind != 0x0Au) g_wet_odd = kind; return 0u; }
    if (kind != 0x12u) return 0u;
    if (night) { if (!gloss && !(plain && lv == 2)) return 0u; }
    else if (!rain) return 0u;
    else if (gloss) { if (def != 0x00312C00u || (vs_va != 0x00314BB8u && vs_va != 0x00316488u)) return 0u; }
    else if (!plain || def != 0x00312A20u || (vs_va != 0x00314840u && vs_va != 0x00313CE0u)) return 0u;
    if (xd3d_state.alpha_blend) { g_wet_k[4]++; return 0u; }
    if (!gloss && !snow && !wet_grey()) { g_rain_k[1]++; return 0u; }
    if (gloss) g_wet_k[0]++; else g_rain_k[0]++;
    if (dpl_wet_old == 1 && lv == 1) return WET_BIT | WET_OLD;
    g_rain_seen = 1;
    if (snow) return WET_BIT | WET_SNOW | (gloss ? 0u : WET_PLAIN) | (dpl_snow_lvl > 0 ? WET_DEEP : 0u);
    return WET_BIT | (gloss ? 0u : WET_PLAIN) | (dpl_wet_old == 2 ? WET_PRJ : 0u);
}
/* gxm110 (12-25, GPU-69): menu row SNOW BY DAY, 0..3 = DARKER, AS AT NIGHT, BRIGHTER, BRIGHTEST; initializer = the row's default. LIVE: a value, no program of its own.
 * dpl_snow_dim: the weather's light on the ground at night over its light now (1 at night, 0.54 at noon), written by the menu file where it writes that light (dpl_menu.c, the RAIN set), every frame.
 * WEATHER holds the shadows at BLOB ONLY, and with that the game draws the ground with the NIGHT program (316B88) at every hour: gxm109 changed the day programs' texts only, which hardly ever draw while it snows */
int dpl_snow_day = 1;
float dpl_snow_dim = 1.0f;
/* what the snow's colour is multiplied by (xv_atest.w of a snow record, 0 on all others and read by no other program): AS AT NIGHT the whole correction, DARKER more, the two others part of it. At night 1 for all four */
static float snow_mul(void)
{
    static const float k[4] = { 1.35f, 1.0f, 0.67f, 0.33f };
    const float d = dpl_snow_dim, m = d > 0.25f ? d < 1.0f ? d : 1.0f : 0.25f;   /* a NaN: 0.25 */
    return 1.0f - (1.0f - m) * k[dpl_snow_day < 0 || dpl_snow_day > 3 ? 1 : dpl_snow_day];
}
/* port (12-26): what a movie sky's record carries in xv_atest.w: how much of it is over the game's own; 0 for wet pavement, as ever */
static float movie_mul(uint32_t vs_va) { return vs_va == WET_SKY_VA ? dpl_movie_k < 1.0f ? dpl_movie_k : 1.0f : 0.0f; }
/* what a WET_BIT record carries in xv_fogcolor.w: R479's program the strength, the ground how much darker it is wet (rain only), the sky the clouds' drift */
static float wet_fog3(uint32_t zbit, uint32_t vs_va)
{
    if (zbit & WET_OLD) return dpl_road_str ? 1.0f : 0.5f;
    if (vs_va == WET_SKY_VA) return g_rain_scroll;
    if (zbit & WET_SNOW) return dpl_snow_lvl < 0 ? 0.0f : dpl_snow_lvl > 3 ? 3.0f : (float)dpl_snow_lvl;   /* gxm100: the row SNOW ON THE GROUND, live */
    return dpl_rain_live == 1 ? 0.15f : 0.0f;
}
static void rain_emit(void);

#elif RAIN_PART == 2
/* The vertex half, for the five ground programs and the dome's: all have the eye in c[0], the normal's unpacking in c[11], local -> world in c[b..b+3], local -> clip
 * in c[b+4..b+7], the position's scale in c[b+8]; b = 16 by night (316B88), 12 for the others; all k higher where the program's window starts lower (its c_base: -12,
 * but -24 for the day's road, 314BB8 and 316488). All read already: nothing more is uploaded */
static int wet_vs2(char **vt, uint32_t va, int c_base, uint32_t at)
{
    char t[1600];
    const int k = -12 - c_base, b = (va == 0x00316B88u ? 16 : 12) + k, sky = va == WET_SKY_VA;
    int n = snprintf(t, sizeof t,
        "    {   // xv wet ground / overcast\n"
        "        float4 wz = c[%d] * v0;\n"
        "        float3 wp = wz.x * c[%d].xyz + wz.y * c[%d].xyz + wz.z * c[%d].xyz + wz.w * c[%d].xyz - c[%d].xyz;\n", b + 8, b, b + 1, b + 2, b + 3, k);
    if (sky)      /* a flat cloud layer over the camera: x and z over the height, linear in the position, so exact whatever the dome's triangles; z = the horizon's fade */
        n += snprintf(t + n, sizeof t - (size_t)n, "        OUT.texcoord1 = float4(0.6 * wp.x, 0.6 * wp.z, wp.y * 0.00125, wp.y + 480.0);\n    }\n");
    else if (at & WET_SNOW)   /* gxm100: the pattern's place, fixed to the ground (a tile of 16 m, whole tiles under the eye taken off); how much the face looks up; the pattern's fade,
                   * out at 46 m: a picture without smaller copies would flicker there */
        n += snprintf(t + n, sizeof t - (size_t)n,
        "        float wn = ((v4.x - c[%d].y) * c[%d].y + (v4.y - c[%d].y) * c[%d].y + (v4.z - c[%d].y) * c[%d].y) * c[%d].w;\n"
        "        float2 we = c[%d].xz * 0.0625;\n"
        "        OUT.texcoord1 = float4(wp.xz * 0.0625 + (we - floor(we)), saturate((wn - 0.35) * 2.5), saturate(1.3 - 0.0006 * dot(wp, wp)));\n"
        "    }\n", k + 11, b, k + 11, b + 1, k + 11, b + 2, k + 11, k);
    else          /* the mirrored view direction, projected; faces that do not look up get a row above the picture, which the copy keeps black */
        n += snprintf(t + n, sizeof t - (size_t)n,
        "        float3 wr = float3(wp.x, -wp.y, wp.z);\n"
        "        float4 wq = dot(wr, c[%d].xyz) * c[%d] + dot(wr, c[%d].xyz) * c[%d] + dot(wr, c[%d].xyz) * c[%d];\n"
        "        float wn = ((v4.x - c[%d].y) * c[%d].y + (v4.y - c[%d].y) * c[%d].y + (v4.z - c[%d].y) * c[%d].y) * c[%d].w;\n"
        "        OUT.texcoord1 = float4(0.5 * (wq.x + wq.w), lerp(0.5 * (wq.w - wq.y), -wq.w, saturate((0.8 - wn) * 10.0)), 0.0, wq.w);\n"
        "    }\n", b, b + 4, b + 1, b + 5, b + 2, b + 6, k + 11, b, k + 11, b + 1, k + 11, b + 2, k + 11);
    if (n <= 0 || (size_t)n >= sizeof t) return 0;
    return replace1(vt, "    OUT.texcoord1 = float4(0.0, 0.0, 0.0, 1.0);\n", t) || replace1(vt, "    OUT.texcoord1 = oT1;\n", t);
}
/* The pixel half. Texture 1 is the copy (or the clouds): by day the road's own sheen sample goes, the mirrored picture is in its place.
 * gxm99: the division is ours, as in R479's program. gxm97 had tex2Dproj(tex1, IN.texcoord1): in Cg the float4 form compares with z (a shadow map), so on the Vita (R480) the
 * ground was noise in steps of 1 / 64; the PC's compiler has no such form and could not show it. Never tex2Dproj with a float4; WET_PRJ is the float3 form */
/* gxm100, the snow on the ground. xv_fogcolor.w = the row SNOW ON THE GROUND, 0..3 (wet_fog3), read at every draw: no compile when it changes. With each step more cover and fewer patches,
 * a whiter snow, a light on it with less colour of the lamps, and a little light of its own */
/* gxm110 (the user: by day too bright, it should look as at night): the colour is right for the night's light (ground light about 0.47); xv_atest.w (snow_mul) takes it down as the light goes up.
 * The same lines in the night's and the day's programs: no jump when the game changes over */
#define SNOW_COL   "(float3(1.38, 1.46, 1.60) * xv_atest.w)"
#define SNOW_TEXT(base, amp, what) \
    "    float xw_l = xv_fogcolor.w, xw_n = tex2D(tex1, IN.texcoord1.xy).r - 0.5;   // xv snow " what "\n" \
    "    xw_n *= IN.texcoord1.w;\n" \
    "    float xw_k = saturate(IN.texcoord1.z * (" base " * xw_l + (" amp " * xw_l) * xw_n));\n" \
    "    float xw_g = dot(v0.rgb, float3(0.3333, 0.3333, 0.3333));\n" \
    "    t0.rgb = lerp(t0.rgb, " SNOW_COL " * (1.0 + xw_l * (0.245 + 0.08 * xw_n)), xw_k);\n" \
    "    v0.rgb = lerp(v0.rgb, float3(xw_g, xw_g, xw_g), xw_k * xw_l * 0.25) + xw_k * xw_l * 0.0065;\n"
/* gxm101: 1 LIGHT = the lines above with the level 0 worked out: the light on the snow stays the game's own */
#define SNOW_LIGHT(base, amp, half, what) \
    "    float xw_n = tex2D(tex1, IN.texcoord1.xy).r * " amp " - " half ";   // xv snow " what ", light\n" \
    "    t0.rgb += saturate(IN.texcoord1.z * (IN.texcoord1.w * xw_n + " base ")) * (" SNOW_COL " - t0.rgb);\n"
static int wet_ps2(char **ft, uint32_t at, int sky)               /* sky: 1 the dome (2 the night's program, 316B88: the same text as the others since gxm110) */
{
    sky = sky == 1;
    char *q;
    const int prj = (at & WET_PRJ) != 0u;
    if ((q = strstr(*ft, "    float4 t1 = tex")) != NULL) {
        char *e = strchr(q, '\n');
        if (!e) return 0;
        static const char z[] = "    float4 t1 = float4(0.0, 0.0, 0.0, 0.0);";
        if ((size_t)(e - q) < sizeof z - 1u) return 0;
        memset(q, ' ', (size_t)(e - q)); memcpy(q, z, sizeof z - 1u);
    }
    if (!strstr(*ft, "    float4 texcoord1   : TEXCOORD1;\n")
        && !replace1(ft, "    float4 texcoord0   : TEXCOORD0;\n", "    float4 texcoord0   : TEXCOORD0;\n    float4 texcoord1   : TEXCOORD1;\n")) return 0;
    if (!replace1(ft, "uniform samplerCUBE tex1,", "uniform sampler2D tex1,") && !strstr(*ft, "uniform sampler2D tex1,")
        && !replace1(ft, "uniform sampler2D tex0,", "uniform sampler2D tex0, uniform sampler2D tex1,")) return 0;
    if (!sky && (at & WET_SNOW)) {   /* gxm100: the snow is laid on the ground's own colour, before the game's light, headlights and fog work on it. The road keeps more bare patches.
     * By night the colour is over 1: the lamps' light on the ground is dim, and snow at night looks brighter than it is; the game's own stages clamp after the light */
        if ((q = strstr(*ft, "    float4 t0 = tex")) == NULL || (q = strchr(q, '\n')) == NULL) return 0;
        const char *const s = !(at & WET_DEEP) ? at & WET_PLAIN ? SNOW_LIGHT("0.95", "0.8", "0.4", "ground") : SNOW_LIGHT("0.76", "1.3", "0.65", "road")
                                             : at & WET_PLAIN ? SNOW_TEXT("0.95 + 0.12", "0.8 - 0.26", "ground") : SNOW_TEXT("0.76 + 0.18", "1.3 - 0.43", "road");
        const size_t a = (size_t)(q + 1 - *ft), l = strlen(s), m = strlen(*ft);
        char *o = (char *)malloc(m + l + 1u);
        if (!o) return 0;
        memcpy(o, *ft, a); memcpy(o + a, s, l); memcpy(o + a + l, *ft + a, m - a + 1u);
        free(*ft); *ft = o;
        return 1;
    }
    if (sky && (at & WET_PLAIN))         /* port (12-26) MOVIE LIGHT: blue, paler to the horizon (the fog's colour), white clouds; the dome's radius is 2600, so sin(elevation) = 0.31 z */
        return replace1(ft, "    return saturate(float4(out_rgb, out_a));\n",
        "    {   // xv movie sky\n"
        "        float wc = tex2D(tex1, IN.texcoord1.xy / max(IN.texcoord1.w, 1.0) + xv_fogcolor.w).r;\n"
        "        float wg = saturate(1.0 - 0.40 * IN.texcoord1.z);\n"
        "        float3 ws = lerp(float3(0.15, 0.34, 0.68), xv_fogcolor.rgb, wg * wg * wg);\n"
        "        ws = lerp(ws, float3(0.97, 0.98, 1.00), saturate((wc - 0.50) * 4.0) * saturate(IN.texcoord1.z * 2.5));\n"
        "        out_rgb = lerp(out_rgb, ws, xv_atest.w);\n"
        "        out_a = lerp(out_a, 1.0, xv_atest.w);\n"
        "    }\n"
        "    return saturate(float4(out_rgb, out_a));\n");
    return replace1(ft, "    return saturate(float4(out_rgb, out_a));\n", sky ?
        "    {   // xv overcast: the fog's colour at the horizon, our clouds above\n"
        "        float wc = tex2D(tex1, IN.texcoord1.xy / max(IN.texcoord1.w, 1.0) + xv_fogcolor.w).r;\n"
        "        out_rgb = xv_fogcolor.rgb * lerp(1.0, 0.6 + 0.65 * wc, saturate(IN.texcoord1.z));\n"
        "        out_a = 1.0;\n"
        "    }\n"
        "    return saturate(float4(out_rgb, out_a));\n" : at & WET_PLAIN ? (prj ?
        "    out_rgb = out_rgb * (1.0 - xv_fogcolor.w * fog.a) + fog.a * 0.35 * tex2Dproj(tex1, float3(IN.texcoord1.xy, IN.texcoord1.w)).rgb;   // xv wet pavement, projected\n"
        "    return saturate(float4(out_rgb, out_a));\n" :
        "    out_rgb = out_rgb * (1.0 - xv_fogcolor.w * fog.a) + fog.a * 0.35 * tex2D(tex1, IN.texcoord1.xy / max(IN.texcoord1.w, 0.001)).rgb;   // xv wet pavement\n"
        "    return saturate(float4(out_rgb, out_a));\n") :
        prj ?
        "    out_rgb = out_rgb * (1.0 - xv_fogcolor.w * fog.a) + fog.a * t0.a * tex2Dproj(tex1, float3(IN.texcoord1.xy, IN.texcoord1.w)).rgb;   // xv wet road, projected\n"
        "    return saturate(float4(out_rgb, out_a));\n" :
        "    out_rgb = out_rgb * (1.0 - xv_fogcolor.w * fog.a) + fog.a * t0.a * tex2D(tex1, IN.texcoord1.xy / max(IN.texcoord1.w, 0.001)).rgb;   // xv wet road\n"
        "    return saturate(float4(out_rgb, out_a));\n");
}

#elif RAIN_PART == 3
#ifndef GL_REPEAT
#define GL_REPEAT 0x2901               /* gxm/xgl_tex.c wrap_of: anything but clamp and mirror */
#endif
#define RAIN_N 800u                      /* streaks: 6 vertices each */
#define RAIN_BX 24.0f                    /* the block of air around the view, metres */
#define RAIN_BY 12.0f
static struct { int ok; float m[4][4], eye[3], fwd[3], fog[3]; rstate_t st; } g_view;   /* this frame's camera, from the first sky / ground draw */
static float g_view_ak[3] = { 0.0f, 0.58f, 1.0f };                /* the copy's angle table: tangent offset, scale, strength by pitch */
static GLuint g_cloud_tex;
static unsigned g_rain_n, g_rain_noview;
/* the camera out of a WET_BIT draw's constants. Rows of the local -> world matrix must be unit vectors (no scale); then clip(p) = sum dot(p - T, axis) * row + row3 */
static void view_take(const rdraw_t *d, const float *vc)
{
    const int b = d->vsva == 0x00316B88u ? 100 : 96;
    if (d->c_n < b + 8) return;                                   /* the rows below are in the draw's window */
    const float (*w)[4] = (const float (*)[4])(const void *)(vc + b * 4), (*k)[4] = w + 4, *e = vc + 84 * 4;
    for (unsigned i = 0; i < 3u; ++i) { const float l = w[i][0] * w[i][0] + w[i][1] * w[i][1] + w[i][2] * w[i][2]; if (!(l > 0.98f && l < 1.02f)) return; }
    for (unsigned r = 0; r < 3u; ++r) for (unsigned j = 0; j < 4u; ++j) g_view.m[r][j] = w[0][r] * k[0][j] + w[1][r] * k[1][j] + w[2][r] * k[2][j];
    for (unsigned j = 0; j < 4u; ++j) {
        float s = k[3][j];
        for (unsigned i = 0; i < 3u; ++i) s += ((e[0] - w[3][0]) * w[i][0] + (e[1] - w[3][1]) * w[i][1] + (e[2] - w[3][2]) * w[i][2]) * k[i][j];
        g_view.m[3][j] = s;
    }
    const float *mx = fabsf(g_view.m[0][3]) > fabsf(g_view.m[2][3]) ? g_view.m[0] : g_view.m[2], *mu = g_view.m[1];
    if (!(fabsf(mx[3]) > 1.0e-3f)) return;                        /* straight up or down */
    const float a = mx[1] / mx[3], dn = mu[1] - mu[3] * a;
    if (!(fabsf(dn) > 1.0e-3f)) return;
    g_view_ak[0] = a; g_view_ak[1] = 1.0f / dn;
    {   /* looking down steeply a mirrored ray can leave behind the camera: the reflection fades out between 25 and 30 degrees */
        const float s = (0.5f + mu[3]) * 12.0f; g_view_ak[2] = s < 0.0f ? 0.0f : s > 1.0f ? 1.0f : s; }
    memcpy(g_view.eye, e, sizeof g_view.eye);
    for (unsigned r = 0; r < 3u; ++r) g_view.fwd[r] = g_view.m[r][3];
    memcpy(g_view.fog, d->fog, sizeof g_view.fog);
    g_view.st = d->st;
    g_view.ok = 1;
}
/* our cloud picture: 256x256, five octaves of value noise that repeats at its edges; made once, on the render thread, at the first rain */
static float cloud_hash(unsigned x, unsigned y, unsigned o) { uint32_t h = x * 374761393u + y * 668265263u + o * 2246822519u; h = (h ^ h >> 13) * 1274126177u; return (float)((h ^ h >> 16) & 0xFFFFu) / 65535.0f; }
static void cloud_make(void)
{
    static int tried;
    if (g_cloud_tex || tried) return;
    tried = 1;
    uint8_t *px = (uint8_t *)malloc(256u * 256u * 4u);
    if (!px) { RLOG("[fail] RAIN: no memory for the cloud picture: a plain grey sky\n"); return; }
    for (unsigned y = 0; y < 256u; ++y) for (unsigned x = 0; x < 256u; ++x) {
        float s = 0.0f, g = 0.5f;
        for (unsigned o = 0; o < 5u; ++o, g *= 0.5f) {
            const unsigned p = 4u << o, c = 256u / p, x0 = x / c, y0 = y / c, x1 = (x0 + 1u) & (p - 1u), y1 = (y0 + 1u) & (p - 1u);
            float fx = (float)(x % c) / (float)c, fy = (float)(y % c) / (float)c;
            fx = fx * fx * (3.0f - 2.0f * fx); fy = fy * fy * (3.0f - 2.0f * fy);
            const float a = cloud_hash(x0, y0, o), b = cloud_hash(x1, y0, o), d = cloud_hash(x0, y1, o), e = cloud_hash(x1, y1, o);
            s += g * (a + (b - a) * fx + (d - a) * fy + (a - b - d + e) * fx * fy);
        }
        s = (s - 0.25f) * 2.0f; s = s < 0.0f ? 0.0f : s > 1.0f ? 1.0f : s;
        memset(px + (y * 256u + x) * 4u, (int)(s * 255.0f + 0.5f), 4u);
    }
    glGenTextures(1, &g_cloud_tex);
    glBindTexture(GL_TEXTURE_2D, g_cloud_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    free(px);
    if (!g_cloud_tex) RLOG("[fail] RAIN: no texture name for the cloud picture: a plain grey sky\n");
    else RLOG("RAIN (gxm97): the cloud picture 256x256 (texture %u)\n", g_cloud_tex);
}
/* The streaks: one draw of RAIN_N thin quads in a block of air ahead of the camera, depth-tested against the scene, no depth write. The vertex program places them:
 * a point of a repeating world pattern, moved by the fall and the wind. A streak is what a drop paints in RAIN_EXP seconds (gxm98): its tail is where the drop was then, seen by
 * the camera of then - moved AND turned - so driving, reversing and turning all lean the rain. Three fall speeds (a.w / 4 picks one), a wind that comes and goes */
#define RAIN_EXP 0.034f
static const char k_rain_vs[] =
    "void main(float4 a : POSITION, uniform float4 m0, uniform float4 m1, uniform float4 m2, uniform float4 m3, uniform float4 bo, uniform float4 of,\n"
    "          uniform float4 ce, uniform float4 tl,\n"
    "          uniform float4 n0, uniform float4 n1, uniform float4 n2, uniform float4 fy, uniform float4 ty, out float4 opos : POSITION, out float2 oa : TEXCOORD0)\n"
    "{\n"
    "    float k = floor(a.w * 0.25), c = a.w - 4.0 * k;\n"
    "    float3 w = k < 0.5 ? float3(1.0, 0.0, 0.0) : k < 1.5 ? float3(0.0, 1.0, 0.0) : float3(0.0, 0.0, 1.0);\n"
    "    float3 p = (frac(a.xyz + float3(of.x, dot(fy.xyz, w), of.z)) - 0.5) * bo.xyz + ce.xyz;\n"
    "    float3 q = p - float3(tl.x, dot(ty.xyz, w), tl.z);\n"
    "    float4 h = m0 * p.x + m1 * p.y + m2 * p.z + m3;\n"
    "    float4 t = n0 * q.x + n1 * q.y + n2 * q.z + m3;\n"
    "    float e = c > 1.5 ? 1.0 : 0.0, s = frac(c * 0.5) > 0.25 ? 1.0 : -1.0;\n"
    "    float2 d = t.xy * h.w - h.xy * t.w;\n"
    "    d.x = d.x * 1.7647;\n"
    "    float2 n = float2(-d.y, d.x) / max(length(d), 0.00001);\n"
    "    n.x = n.x / 1.7647;\n"
    "    float4 o = h + (t - h) * e;\n"
    "    o.xy = o.xy + n * (s * bo.w * o.w);\n"
    "    opos = min(h.w, t.w) > 0.5 ? float4(o.xy, o.z * 0.9999, o.w) : float4(0.0, 0.0, 2.0, 1.0);\n"
    "    oa = float2(of.w * (1.0 - 0.8 * e) * saturate(h.w - 0.5) * saturate(2.0 - h.w * 0.1), 0.0);\n"
    "}\n";
/* gxm100, the flakes: the same points, the same moves; a soft spot as wide as it is far (tl.w, at least bo.w), drawn out along its way while the shutter is open, fainter then. ce.w = time */
static const char k_snow_vs[] =
    "void main(float4 a : POSITION, uniform float4 m0, uniform float4 m1, uniform float4 m2, uniform float4 m3, uniform float4 bo, uniform float4 of,\n"
    "          uniform float4 ce, uniform float4 tl,\n"
    "          uniform float4 n0, uniform float4 n1, uniform float4 n2, uniform float4 fy, uniform float4 ty, out float4 opos : POSITION, out float3 oa : TEXCOORD0)\n"
    "{\n"
    "    float k = floor(a.w * 0.25), c = a.w - 4.0 * k;\n"
    "    float3 w = k < 0.5 ? float3(1.0, 0.0, 0.0) : k < 1.5 ? float3(0.0, 1.0, 0.0) : float3(0.0, 0.0, 1.0);\n"
    "    float3 p = (frac(a.xyz + float3(of.x, dot(fy.xyz, w), of.z)) - 0.5) * bo.xyz + ce.xyz;\n"
    "    p.x = p.x + 0.15 * sin(ce.w * 1.7 + a.x * 40.0);\n"
    "    p.z = p.z + 0.15 * sin(ce.w * 1.4 + a.y * 40.0);\n"
    "    float3 q = p - float3(tl.x, dot(ty.xyz, w), tl.z);\n"
    "    float4 h = m0 * p.x + m1 * p.y + m2 * p.z + m3;\n"
    "    float4 t = n0 * q.x + n1 * q.y + n2 * q.z + m3;\n"
    "    float e = c > 1.5 ? 1.0 : 0.0, s = frac(c * 0.5) > 0.25 ? 1.0 : -1.0, f = e * 2.0 - 1.0;\n"
    "    float2 d = t.xy / max(t.w, 0.1) - h.xy / max(h.w, 0.1);\n"
    "    d.x = d.x * 1.7647;\n"
    "    float l = length(d), r = max(tl.w / max(h.w, 0.1), bo.w);\n"
    "    float2 g = l > 0.0002 ? d / l : float2(0.0, 1.0);\n"
    "    float2 n = float2(-g.y, g.x) * (s * r) + g * (f * r);\n"
    "    n.x = n.x / 1.7647;\n"
    "    float4 o = h + (t - h) * e;\n"
    "    o.xy = o.xy + n * o.w;\n"
    "    opos = min(h.w, t.w) > 0.5 ? float4(o.xy, o.z * 0.9999, o.w) : float4(0.0, 0.0, 2.0, 1.0);\n"
    "    oa = float3(s, f, of.w * saturate(h.w - 0.5) * saturate(2.0 - h.w * 0.1) * r / (r + 0.3 * l));\n"
    "}\n";
static const char k_snow_fs[] =
    "float4 main(float3 oa : TEXCOORD0, uniform float4 col) : COLOR\n"
    "{ return float4(col.rgb, oa.z * saturate(1.5 - 1.5 * oa.x * oa.x) * saturate(1.5 - 1.5 * oa.y * oa.y)); }\n";
static const char k_rain_fs[] =
    "float4 main(float2 oa : TEXCOORD0, uniform float4 col) : COLOR\n"
    "{ return float4(col.rgb, oa.x); }\n";
static void wheel_exec(const wx_rec_t *r);    /* gxm100: gxm/wheel.inc, part 2 */
static void exec_rain(uint8_t *pl)
{
    const wx_rec_t *const wx = (const wx_rec_t *)(const void *)pl;   /* gxm100: this frame's wheels (gxm/wheel.inc) */
    const unsigned snow = wx->mode == 2u;
    static GLuint progs[2]; static GLint us[2][14]; static float *vb; static int bads[2];
    static const char *const un[14] = { "m0", "m1", "m2", "m3", "bo", "of", "ce", "tl", "col", "n0", "n1", "n2", "fy", "ty" };
    static double off[3], offy[3], wt; static uint64_t last; static float eye0[3], cam[3], m0[3][4];   /* m0 (gxm98): the camera's axes at the last streaks */
    if (!g_view.ok) { g_rain_noview++; return; }
    wheel_exec(wx);                           /* under the streaks */
    if (bads[snow]) return;
    GLint *const u = us[snow];
    if (!progs[snow]) {
        static fxsh_t sh[2];
        if (!fx_shaders(&sh[snow], snow ? k_snow_vs : k_rain_vs, snow ? k_snow_fs : k_rain_fs, snow ? "SNOW" : "RAIN")) return;   /* port */
        const GLuint v = compile(GL_CG_VERTEX_SHADER_EXT, snow ? k_snow_vs : k_rain_vs, snow ? "snow vs" : "rain vs"), f = compile(GL_CG_FRAGMENT_SHADER_EXT, snow ? k_snow_fs : k_rain_fs, snow ? "snow fs" : "rain fs");
        const int had = vb != NULL;           /* the other weather made the corners: the same ones */
        if (!had) vb = v && f ? (float *)gpu_alloc(RAIN_N * 6u * 16u) : NULL;
        if (!vb || !v || !f) { bads[snow] = 1; RLOG("[fail] %s: no %s (shaders %u / %u, corners %s)\n", snow ? "SNOW" : "RAIN", snow ? "flakes" : "streaks", v, f, v && f ? "not allocated" : "not tried"); return; }
        const GLuint prog = progs[snow] = glCreateProgram();
        glAttachShader(prog, v); glAttachShader(prog, f);
        glBindAttribLocation(prog, 0, "a");
        glLinkProgram(prog);
        for (unsigned i = 0; i < 14u; ++i) { u[i] = glGetUniformLocation(prog, un[i]); if (u[i] < 0) RLOG("[fail] %s: the %s' shader has no uniform %s\n", snow ? "SNOW" : "RAIN", snow ? "flakes" : "streaks", un[i]); }
        static const float k[6] = { 0.0f, 1.0f, 2.0f, 2.0f, 1.0f, 3.0f };
        if (!had) for (unsigned i = 0; i < RAIN_N; ++i) for (unsigned j = 0; j < 6u; ++j) {
            float *q = vb + (i * 6u + j) * 4u;
            q[0] = cloud_hash(i, 1u, 11u); q[1] = cloud_hash(i, 2u, 12u); q[2] = cloud_hash(i, 3u, 13u); q[3] = k[j] + 4.0f * (float)(i % 3u);
        }
        RLOG("%s: %u %s, one draw\n", snow ? "SNOW (gxm100)" : "RAIN (gxm97)", RAIN_N, snow ? "flakes" : "streaks");
    }
    const uint64_t now = sceKernelGetProcessTimeWide();
    double dt = last ? (double)(now - last) * 1.0e-6 : 0.0;
    last = now; if (dt > 0.1) dt = 0.1;
    wt += dt; if (wt > 3600.0) wt -= 3600.0;
    static const float falls[2][3] = { { -12.5f, -15.0f, -17.5f }, { -1.1f, -1.5f, -2.0f } };      /* gxm98: three sizes of drops; gxm100: of flakes */
    const float *const fall = falls[snow], ex = snow ? 0.017f : RAIN_EXP;
    /* the wind: two slow swings on each axis (7.2 and 3 s; 9 and 4 s: whole numbers of them in wt's hour), so the rain drifts, never jumps; metres a second */
    const float vel[3] = { 1.4f + 2.2f * sinf((float)wt * 0.872665f) + 0.8f * sinf((float)wt * 2.094395f + 1.0f), fall[1], 0.8f + 1.7f * sinf((float)wt * 0.698132f + 2.0f) + 0.6f * sinf((float)wt * 1.570796f) };
    static const float box[3] = { RAIN_BX, RAIN_BY, RAIN_BX };
    float o[3], ce[3], tl[3], tn = 0.0f, mv = 0.0f;
    for (unsigned i = 0; i < 3u; ++i) mv += fabsf(g_view.eye[i] - eye0[i]);
    for (unsigned i = 0; i < 3u; ++i) {
        const float s = dt > 0.004 && mv < 12.0f ? (float)((g_view.eye[i] - eye0[i]) / dt) : 0.0f;   /* a cut of the camera: no speed */
        cam[i] += (s - cam[i]) * 0.5f; eye0[i] = g_view.eye[i];
        off[i] += vel[i] * dt / box[i]; off[i] -= floor(off[i]);
        ce[i] = g_view.fwd[i] * 11.0f;
        const double f = off[i] - ((double)g_view.eye[i] + ce[i]) / box[i] + 0.5;
        o[i] = (float)(f - floor(f));
        tl[i] = (vel[i] - cam[i]) * ex; tn += tl[i] * tl[i];
    }
    float ts = 1.0f, fy[3], ty[3], nn[3][4];
    if (tn > 2.25f) ts = 1.5f / sqrtf(tn);
    for (unsigned k = 0; k < 3u; ++k) {                           /* gxm98: each fall speed's own height in the pattern and its own tail */
        offy[k] += fall[k] * dt / box[1]; offy[k] -= floor(offy[k]);
        const double f = offy[k] - ((double)g_view.eye[1] + ce[1]) / box[1] + 0.5;
        fy[k] = (float)(f - floor(f)); ty[k] = (fall[k] - cam[1]) * ex * ts;
    }
    for (unsigned i = 0; i < 3u; ++i) tl[i] *= ts;
    /* gxm98: the camera's axes RAIN_EXP seconds ago, on the line from this frame's to the last streaks' (a turn of a few degrees). No turn over a cut or a long stop; at most
     * ~6 degrees of it, so a quick look round does not draw lines across the screen */
    float d2 = 0.0f;
    for (unsigned r = 0; r < 3u; ++r) { const float d = g_view.m[r][3] - m0[r][3]; d2 += d * d; }   /* the forward axis: 2 sin(half the turn), squared */
    float b = dt > 0.004 && dt < 0.1 && mv < 12.0f && d2 < 0.12f ? ex / (float)dt : 0.0f;
    if (b > 1.5f) b = 1.5f;
    if (b * b * d2 > 0.011f) b = 0.105f / sqrtf(d2);
    for (unsigned r = 0; r < 3u; ++r) for (unsigned j = 0; j < 4u; ++j) { nn[r][j] = g_view.m[r][j] + (m0[r][j] - g_view.m[r][j]) * b; m0[r][j] = g_view.m[r][j]; }
    rstate_t st = g_view.st;
    st.blend = 1; st.bsrc = GL_SRC_ALPHA; st.bdst = GL_ONE_MINUS_SRC_ALPHA; st.beq = GL_FUNC_ADD;
    st.depth = 1; st.dfunc = GL_LEQUAL; st.dmask = 0; st.cmask = 0x00010101u; st.cull = 0; st.stencil = 0; st.po = 0;
    gs_invalidate();
    state_apply(&st);
    glUseProgram(progs[snow]);
    for (unsigned i = 0; i < 4u; ++i) glUniform4f(u[i], g_view.m[i][0], g_view.m[i][1], g_view.m[i][2], g_view.m[i][3]);
    float py = 0.0f; for (unsigned i = 0; i < 3u; ++i) py += g_view.m[i][1] * g_view.m[i][1];
    glUniform4f(u[4], box[0], box[1], box[2], snow ? 0.0030f : 0.0026f);
    glUniform4f(u[5], o[0], o[1], o[2], snow ? 0.9f : 0.5f);
    glUniform4f(u[6], ce[0], ce[1], ce[2], snow ? (float)wt : 0.0f);
    glUniform4f(u[7], tl[0], tl[1], tl[2], snow ? 0.028f * sqrtf(py) : 0.0f);
    for (unsigned i = 0; i < 3u; ++i) glUniform4f(u[9u + i], nn[i][0], nn[i][1], nn[i][2], nn[i][3]);
    glUniform4f(u[12], fy[0], fy[1], fy[2], 0.0f);
    glUniform4f(u[13], ty[0], ty[1], ty[2], 0.0f);
    if (snow) glUniform4f(u[8], g_view.fog[0] * 0.45f + 0.60f, g_view.fog[1] * 0.45f + 0.61f, g_view.fog[2] * 0.45f + 0.63f, 1.0f);
    else glUniform4f(u[8], g_view.fog[0] * 0.45f + 0.44f, g_view.fog[1] * 0.45f + 0.46f, g_view.fog[2] * 0.45f + 0.49f, 1.0f);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo_attr[0]);
    vglBufferData(GL_ARRAY_BUFFER, vb);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, (const void *)0);
    glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(RAIN_N * 6u));
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    gs_invalidate();                          /* the next game draw sends its own state */
    g_rain_n++;
}
/* the streaks' record: once a frame, when the game leaves its own target after the city, or at the first draw of the HUD or of the glow chain. The recording thread */
static void rain_emit(void)
{
    if (!dpl_rain_live || !g_rain_seen || g_rain_done || g_glr_rec) return;
    g_rain_done = 1;
    memcpy(rq_begin((uint32_t)sizeof g_wx), &g_wx, sizeof g_wx);   /* gxm100: the wheels, as the last present saw them */
    rq_commit(exec_rain);
    g_rain_k[3]++;
}
#endif
#undef RAIN_PART
