/* port (2026-12-26, research/port_hdswap_1226, the user: "can we get the same reflection effect based on the environment, like in the movies"). Menu row CAR REFLECTIONS
 * (dpl_car_env): the cars' paint, chrome and glass mirror what is around them - a small copy of the last frame - instead of the game's one fixed picture. NOT EXACT, default
 * GAME: then no bit is set and every text and record stays as it was.
 * Key bit 18 of `at` (CAR_BIT) on the cars' program 318C60 with the pixel programs 313560 (body, wheels, inside) and 313470 (glass): a program of its own, with the plain one
 * standing in while it compiles. The vertex half sends the mirrored view direction as the camera sees it (one that goes backward is turned to the front), how flat the view
 * is, and the sun; the pixel half looks up the copy: more at a flat angle, less from the front, as paint does. xv_atest.w = the row's strength. */
#define CAR_BIT 0x40000u
#if CARENV_PART == 1
static unsigned g_env_drawn, g_env_n, g_env_copies;       /* the render thread's: draws this frame; since the 5 s line */
static uint32_t car_key(uint32_t def) { return (def == 0x00313560u || def == 0x00313470u) && g_fbo_on && !xd3d_offscreen_rt ? CAR_BIT : 0u; }
static float car_mul(void) { return dpl_car_env == 2 ? 1.7f : 1.0f; }

#elif CARENV_PART == 2
static int line_put(char **s, const char *head, const char *rep)   /* the whole line that starts with head becomes rep */
{
    char *q = strstr(*s, head), *e = q ? strchr(q, '\n') : NULL;
    if (!e) return 0;
    const size_t a = (size_t)(q - *s), r = strlen(rep), z = strlen(e);
    char *o = (char *)malloc(a + r + z + 1u);
    if (!o) return 0;
    memcpy(o, *s, a); memcpy(o + a, rep, r); memcpy(o + a + r, e, z + 1u);
    free(*s); *s = o;
    return 1;
}
static int car_vs(char **vt, int c_base)       /* c[0] the eye, c[5] the sun's direction, c[3] its colour, c[12..15] local -> world, c[16..19] local -> clip; r4 = place - eye, r11.w = r4 . normal, oT1 = the mirrored view, all still there at the end */
{
    char t[1400];
    const int k = -12 - c_base;
    const int n = snprintf(t, sizeof t,
        "    {   // xv car mirror\n"
        "        float3 xr = normalize(oT1.xyz);\n"
        "        float3 xh = c[%d].xyz * c[%d].w + c[%d].xyz * c[%d].w + c[%d].xyz * c[%d].w;\n"
        "        xh = normalize(float3(xh.x, 0.0, xh.z));\n"
        "        float xs = dot(xr, -c[%d].xyz) * saturate(2.0 * c[%d].y);\n"
        "        xr -= 2.0 * min(dot(xr, xh), 0.0) * xh;\n"
        "        float4 xq = dot(xr, c[%d].xyz) * c[%d] + dot(xr, c[%d].xyz) * c[%d] + dot(xr, c[%d].xyz) * c[%d];\n"
        "        OUT.texcoord1 = float4(xq.x, xq.y, xq.w, xs);\n"
        "        float xf = 1.0 - saturate(-r11.w * rsqrt(max(dot(r4.xyz, r4.xyz), 0.0001)));\n"
        "        OUT.color1.a = xf * xf * xf;\n"
        "    }\n", 12 + k, 16 + k, 13 + k, 17 + k, 14 + k, 18 + k, 5 + k, 3 + k, 12 + k, 16 + k, 13 + k, 17 + k, 14 + k, 18 + k);
    return n > 0 && (size_t)n < sizeof t && replace1(vt, "    OUT.texcoord1 = oT1;\n", t);
}
static int car_ps(char **ft)
{
    const int glass = strstr(*ft, "float3 A = saturate(psc[3].aaa), B = (t1.rgb)") != NULL;
    if (!replace1(ft, "uniform samplerCUBE tex1,", "uniform sampler2D tex1,") && !strstr(*ft, "uniform sampler2D tex1,")) return 0;
    return line_put(ft, "    float4 t1 = tex",
        "    float3 xe = normalize(IN.texcoord1.xyz);   // xv car mirror\n"
        "    float4 t1 = float4(tex2D(tex1, float2(0.5 + 0.49 * xe.x, 0.5 - 0.49 * max(xe.y, -0.1))).rgb * (1.0 - 0.45 * saturate(-3.0 * xe.y)), 0.0);\n"
        "    float xw = 0.0;")
        && (glass ? line_put(ft, "        float3 A = saturate(psc[3].aaa), B = (t1.rgb)",
                        "        xw = saturate((0.22 + 1.1 * IN.color1.a) * xv_atest.w);\n"
                        "        float3 A = float3(0.0, 0.0, 0.0), B = (t1.rgb), C = (r0.rgb), D = float3(1.0 - xw, 1.0 - xw, 1.0 - xw);")
                  : line_put(ft, "        float3 A = saturate(t0.aaa), B = (t1.rgb)",
                        "        xw = saturate(t0.a * (0.5 + 1.4 * IN.color1.a) * xv_atest.w);\n"
                        "        float3 A = float3(0.0, 0.0, 0.0), B = (t1.rgb), C = (r0.rgb), D = float3(1.0 - xw, 1.0 - xw, 1.0 - xw);"))
        && line_put(ft, "    // ---- final combiner", glass ?
                        "    r0 = float4(r0.rgb + t1.rgb * xw + pow(saturate(IN.texcoord1.w), 60.0) * 0.8, max(r0.a, xw));   // xv car mirror\n    // ---- final combiner" :
                        "    r0.rgb = r0.rgb + t1.rgb * xw + pow(saturate(IN.texcoord1.w), 48.0) * t0.a;   // xv car mirror\n    // ---- final combiner");
}

#elif CARENV_PART == 3
/* the shown part of the frame into the small copy, before the HUD (exec_own) or at the present: wet_copy's way, 8 taps a texel, nothing darkened. The render thread */
static void env_copy(const uint32_t *pl)
{
    static GLuint prog; static GLint u_tex, u_st; static float *vb; static unsigned vi; static fxsh_t sh;
    static const char vs[] =
        "void main(float2 pos : POSITION, float2 uv : TEXCOORD0, out float4 opos : POSITION, out float2 ouv : TEXCOORD0)\n"
        "{ opos = float4(pos, 0.5, 1.0); ouv = uv; }\n";
    static const char fs[] =
        "float4 main(float2 uv : TEXCOORD0, uniform sampler2D tex, uniform float4 st) : COLOR\n"
        "{\n"
        "    float3 s = tex2D(tex, uv + float2(-st.x, -3.0 * st.y)).rgb + tex2D(tex, uv + float2(st.x, -3.0 * st.y)).rgb\n"
        "             + tex2D(tex, uv + float2(-st.x, -st.y)).rgb + tex2D(tex, uv + float2(st.x, -st.y)).rgb\n"
        "             + tex2D(tex, uv + float2(-st.x, st.y)).rgb + tex2D(tex, uv + float2(st.x, st.y)).rgb\n"
        "             + tex2D(tex, uv + float2(-st.x, 3.0 * st.y)).rgb + tex2D(tex, uv + float2(st.x, 3.0 * st.y)).rgb;   // cars\n"
        "    return float4(s * 0.125, 1.0);\n"
        "}\n";
    if (g_env_bad) return;
    env_make();
    if (g_env_bad || !fx_shaders(&sh, vs, fs, "CAR REFLECTIONS")) return;
    if (!prog) {
        GLuint v = compile(GL_CG_VERTEX_SHADER_EXT, vs, "car mirror vs"), f = compile(GL_CG_FRAGMENT_SHADER_EXT, fs, "car mirror fs");
        if (!v || !f || !(vb = (float *)gpu_alloc(4u * 16u * 16u))) { g_env_bad = 1; RLOG("[fail] CAR REFLECTIONS: the copy's shaders or corners: the cars mirror nothing\n"); return; }
        prog = glCreateProgram();
        glAttachShader(prog, v); glAttachShader(prog, f);
        glBindAttribLocation(prog, 0, "pos"); glBindAttribLocation(prog, 1, "uv");
        glLinkProgram(prog);
        u_tex = glGetUniformLocation(prog, "tex"); u_st = glGetUniformLocation(prog, "st");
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
    glBindFramebuffer(GL_FRAMEBUFFER, g_env_fbo);
    sc_off(); glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, WET_W, WET_H);
    glUseProgram(prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_fbo_tex);
    if (u_tex >= 0) glUniform1i(u_tex, 0);
    if (u_st >= 0) glUniform4f(u_st, 1.0f / (float)g_tw, 1.0f / (float)g_th, 0.0f, 0.0f);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo_attr[0]);
    vglBufferData(GL_ARRAY_BUFFER, q);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (const void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (const void *)8);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    g_env_copies++;
}
#endif
#undef CARENV_PART
