/* gxm/wheel.inc (GPU backend 12-23, gxm100 WHEEL SPRAY + TRACKS, GPU-56, research/gpu_weather_1223r2; the user's ask of 12-23, ADD96 BA398). Included twice by dpl_render_vgl.c:
 * WHEEL_PART 1 (the game thread, at the present: where the wheels are), 2 (the render thread: the marks on the ground, the spray, their two draws).
 *
 * WHERE THE WHEELS ARE. The vehicle list (VS = [339C10h] - 4: the count at +190h, 12 bytes an entry from +10h) names the cars; car +2Ch is its body (vtable 2F6ED8h), body +50h its place,
 * body +80h..+8Ch the four wheels' records: front left, rear left, front right, rear right. A record: +30h the point on the ground, +40h its speed (metres a second), +60h the spring's
 * travel, +68h the surface (-1: nothing under the wheel), +70h the slip. Read only; nothing of the game's is written. Seen in 113 snapshots, 2,472 wheels.
 * The game's own tyre list ([[339AB8h] + 4] + 2284h) fires on wheelspin only, so it is not used.
 * gxm101 (12-24, GPU-57, research/gpu_wheels4_1224; ADD96 BA417, BA418): all four wheels. Our order: 0 rear left, 1 rear right, 2 front left, 3 front right. */
#if WHEEL_PART == 1
#define WX_CARS 4u                       /* the player's car and the nearest three */
#define WX_FAR  70.0f                    /* metres from the camera */
typedef struct { uint32_t car, me, on; float p[4][3], v[4][3], slip; } wx_car_t;   /* on: bit w: that wheel stands on something */
typedef struct { uint32_t n, seq, paused, mode; wx_car_t c[WX_CARS]; } wx_rec_t;    /* mode: 1 rain, 2 snow; n 0 with the row OFF */
static wx_rec_t g_wxh[2];                /* the game thread's last two looks */
static wx_rec_t g_wx;                    /* the one that belongs to the frame drawn next: copied into the streaks' record (rain_emit) */
static uint32_t g_wxh_fr[2]; static int g_wx_hand;   /* the frame of each look; 1: this look runs inside dpl_offload_handoff */
static float g_wx_eye[3];                /* the render thread's last camera; three plain floats: an old or mixed one only changes which cars are near */
static uint32_t g_wx_us, g_wx_un, g_wx_carn, g_wx_fr;   /* for the 5 s line: the sampled time (1 call in 32), cars */
#define WX_PTR(p) ((p) >= 0x80000000u && (p) < 0x84000000u)
static void wheel_look(wx_rec_t *g)
{
    if (!dpl_rain_live || (!dpl_wheel_fx && !(dpl_car_mirror && dpl_rain_live == 1))) return;
    uint32_t vs = X_M32(0x00339C10u);
    if (!WX_PTR(vs)) return;
    vs -= 4u;
    uint32_t n = X_M32(vs + 0x190u); if (n > 32u) n = 32u;
    struct { uint32_t car, body, me; float d; } b[WX_CARS]; unsigned nb = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t car = X_M32(vs + 0x10u + 12u * i);
        if (!WX_PTR(car)) continue;
        const uint32_t body = X_M32(car + 0x2Cu);
        if (!WX_PTR(body) || X_M32(body) != 0x002F6ED8u) continue;
        const uint32_t me = X_M32(car + 0x9Cu) == 1u;
        float p[3]; for (unsigned k = 0; k < 3u; ++k) { const uint32_t u = X_M32(body + 0x50u + 4u * k); memcpy(&p[k], &u, 4); }
        const float dx = p[0] - g_wx_eye[0], dy = p[1] - g_wx_eye[1], dz = p[2] - g_wx_eye[2];
        float d = dx * dx + dy * dy + dz * dz;
        if (!(d < WX_FAR * WX_FAR)) continue;
        if (me) d = -1.0f;                                        /* the player's car first */
        unsigned j = nb < WX_CARS ? nb++ : WX_CARS;
        if (j == WX_CARS) { if (d >= b[WX_CARS - 1u].d) continue; j = WX_CARS - 1u; }
        while (j && b[j - 1u].d > d) { b[j] = b[j - 1u]; --j; }
        b[j].car = car; b[j].body = body; b[j].me = me; b[j].d = d;
    }
    for (unsigned i = 0; i < nb; ++i) {
        wx_car_t *o = &g->c[g->n];
        float c[3]; for (unsigned k = 0; k < 3u; ++k) { const uint32_t u = X_M32(b[i].body + 0x50u + 4u * k); memcpy(&c[k], &u, 4); }
        o->car = b[i].car; o->me = b[i].me; o->on = 0u; o->slip = 0.0f;
        for (unsigned w = 0; w < 4u; ++w) {
            const uint32_t q = X_M32(b[i].body + 0x80u + 8u * (w & 1u) + (w < 2u ? 4u : 0u));
            if (!WX_PTR(q)) continue;
            uint32_t u[8];
            for (unsigned k = 0; k < 3u; ++k) { u[k] = X_M32(q + 0x30u + 4u * k); u[3u + k] = X_M32(q + 0x40u + 4u * k); }
            u[6] = X_M32(q + 0x60u); u[7] = X_M32(q + 0x70u);
            float f[8]; memcpy(f, u, sizeof f);
            const float dx = f[0] - c[0], dy = f[1] - c[1], dz = f[2] - c[2];
            if (X_M32(q + 0x68u) == 0xFFFFFFFFu || !(f[6] > 0.0f) || !(dx * dx + dz * dz < 144.0f) || !(dy > -2.5f && dy < 1.0f)) continue;   /* in the air, or a record of long ago */
            if (!(f[3] * f[3] + f[4] * f[4] + f[5] * f[5] < 10000.0f)) continue;
            memcpy(o->p[w], f, 12); memcpy(o->v[w], f + 3, 12);
            if (f[7] > o->slip) o->slip = f[7];
            o->on |= 1u << w;
        }
        g->n++;                                                   /* on == 0 too: the marks end there */
    }
}
/* WHICH LOOK BELONGS TO THE PICTURE. The game draws in frame N what frame N-1's traversal wrote down, and the ticks run in between. The hand-off to the draw core comes after the ticks: a look
 * there is one frame newer than the car in the picture (seen in snapshots taken there: the player's car lies 2, 3 and 3 whole ticks behind its body), so the look before it is the right one.
 * Without the hand-off the look is at the present, after the traversal and before the ticks: that one is right itself. A frame off is 0.8 m at 86 km/h */
static __attribute__((noinline)) void wheel_sample(int paused)
{
    static uint32_t seq;
    const uint32_t k = ++seq & 1u;
    const uint64_t t0 = (seq & 31u) == 0u ? sceKernelGetProcessTimeWide() : 0u;
    wx_rec_t *const g = &g_wxh[k];
    g->n = 0u; g_wxh_fr[k] = g_frame;
    wheel_look(g);
    g_wx_carn += g->n; g_wx_fr++;
    if (g_wx_hand) { const wx_rec_t *const b = &g_wxh[k ^ 1u]; g_wx = *b; if (g_frame - g_wxh_fr[k ^ 1u] > 2u || (!dpl_wheel_fx && !dpl_car_mirror)) g_wx.n = 0u; }
    else g_wx = *g;
    g_wx.seq = seq; g_wx.paused = (uint32_t)paused; g_wx.mode = (uint32_t)dpl_rain_live;
    if (t0) { g_wx_us += (uint32_t)(sceKernelGetProcessTimeWide() - t0); g_wx_un++; }
}

#elif WHEEL_PART == 2
#define WT_ME   640u                     /* mark pieces for the player's car, */
#define WT_ALL  1024u                    /* and for the others behind them */
#define WP_ALL  2048u                    /* specks of water / snow in the air */
#define WX_KEEP 8u
/* The marks: strips of flat pieces along each wheel's way, one draw. A corner = place, the time it was made, the side, its strength. The depth is pulled a little to the
 * camera (m3's part, the near plane's, grows by 1.2 %: the same as 1.2 % nearer), so the road's own surface does not hide them */
static const char k_wt_vs[] =
    "void main(float4 a : POSITION, float2 b : TEXCOORD0, uniform float4 m0, uniform float4 m1, uniform float4 m2, uniform float4 m3, uniform float4 ey, uniform float4 lf,\n"
    "          out float4 opos : POSITION, out float2 oa : TEXCOORD0)\n"
    "{\n"
    "    float3 p = a.xyz - ey.xyz;\n"
    "    float4 h = m0 * p.x + m1 * (p.y + 0.02) + m2 * p.z + m3;\n"
    "    float t = ey.w - a.w;\n"
    "    oa = float2(b.x, b.y * lf.z * saturate((lf.y - t) * lf.x) * saturate(2.0 - h.w * lf.w));\n"
    "    opos = t < lf.y ? float4(h.xy, h.z + m3.z * 0.012, h.w) : float4(0.0, 0.0, 2.0, 1.0);\n"
    "}\n";
static const char k_wt_fs[] =
    "float4 main(float2 oa : TEXCOORD0, uniform float4 col) : COLOR\n"
    "{ return float4(col.rgb, oa.y * saturate(2.5 - 2.5 * abs(oa.x))); }\n";
/* The spray (rev 2, the user: specks like the sparks', no smoke): thin streaks of water, small lumps of snow, one draw. A corner = where the speck left the wheel and when, its speed, the corner
 * with 4 x its size step. Each end has its own depth (gxm101): a tail that is still under the car stays behind it. The vertex program flies it; its tail is where it was sz.z seconds ago, seen from a camera that moves with cv (metres a second) */
static const char k_wp_vs[] =
    "void main(float4 a : POSITION, float4 b : TEXCOORD0, uniform float4 m0, uniform float4 m1, uniform float4 m2, uniform float4 m3, uniform float4 ey, uniform float4 sp, uniform float4 sz,\n"
    "          uniform float4 cv, out float4 opos : POSITION, out float3 oa : TEXCOORD0)\n"
    "{\n"
    "    float t = ey.w - a.w, u = t / sp.z, k = floor(b.w * 0.25), c = b.w - 4.0 * k;\n"
    "    float s = frac(c * 0.5) > 0.25 ? 1.0 : -1.0, e = c > 1.5 ? 1.0 : 0.0, f = e * 2.0 - 1.0;\n"
    "    float3 p = a.xyz - ey.xyz + b.xyz * t;\n"
    "    p.y = p.y - sp.w * t * t;\n"
    "    float3 v = b.xyz - cv.xyz;\n"
    "    v.y = v.y - 2.0 * sp.w * t;\n"
    "    float3 q = p - v * sz.z;\n"
    "    float4 h = m0 * p.x + m1 * p.y + m2 * p.z + m3;\n"
    "    float4 g = m0 * q.x + m1 * q.y + m2 * q.z + m3;\n"
    "    float hw = max(h.w, 0.1);\n"
    "    float2 d = g.xy / max(g.w, 0.1) - h.xy / hw;\n"
    "    d.x = d.x * 1.7647;\n"
    "    float l = length(d), r = max(sz.x * (0.6 + 0.1 * k) * sp.y / hw, 0.003);\n"
    "    float2 n = l > 0.0005 ? d / l : float2(0.0, 1.0);\n"
    "    float2 o = d * e + float2(-n.y, n.x) * (s * r) + n * (f * r);\n"
    "    o.x = o.x / 1.7647;\n"
    "    float4 w = h + (g - h) * e;\n"
    "    opos = u < 1.0 && min(h.w, g.w) > 1.2 ? float4((h.xy / hw + o) * w.w, w.z, w.w) : float4(0.0, 0.0, 2.0, 1.0);\n"
    "    oa = float3(s, f, sz.y * saturate((1.0 - u) * 2.5) * saturate(h.w - 1.2) * saturate(2.0 - h.w * 0.03) * r / (r + 0.12 * l));\n"
    "}\n";
static const char k_wp_fs[] =
    "float4 main(float3 oa : TEXCOORD0, uniform float4 col) : COLOR\n"
    "{ return float4(col.rgb, saturate(oa.z * saturate(1.0 - dot(oa.xy, oa.xy)))); }\n";
/* the rows WATER / SNOW FROM THE WHEELS: A few, B many, C a big splash; [0] rain, [1] snow. How many a metre driven, how fast up, sideways, a speck's half width, how far it stays behind the car,
 * its life, half its weight, the shutter, how solid */
static const struct { float n, up, side, r, back, life, g, ex, al; } k_wp[2][3] = {
    { { 10.0f, 2.4f, 1.1f, 0.011f, 0.45f, 0.50f, 4.9f, 0.034f, 1.00f }, { 24.0f, 3.2f, 1.6f, 0.013f, 0.55f, 0.55f, 4.9f, 0.042f, 1.15f }, { 42.0f, 4.6f, 2.8f, 0.016f, 0.65f, 0.62f, 4.9f, 0.050f, 1.30f } },
    { { 10.0f, 1.8f, 0.9f, 0.013f, 0.45f, 0.60f, 3.0f, 0.006f, 1.00f }, { 24.0f, 2.6f, 1.4f, 0.016f, 0.55f, 0.65f, 3.0f, 0.006f, 1.00f }, { 42.0f, 3.6f, 2.4f, 0.020f, 0.65f, 0.72f, 3.0f, 0.006f, 1.00f } } };
/* the front wheels throw this much of it, by the row's choice: the four together stay in the room for specks and in the picture's share */
static const float k_wf[3] = { 1.0f, 0.6f, 0.3f };
/* SNOW FROM THE WHEELS = B goes with the speed (the user's pick): A's when slow, B's when fast, smooth in between */
#define WP_SLOW 8.0f                     /* metres a second: 29 km/h, 18 mph */
#define WP_FAST 20.0f                    /* 72 km/h, 45 mph */
#define WX_SEG  16u
typedef struct { float a[2], b[2], sa, sb, ta, tb; } wx_seg_t;   /* a piece as it lies on the ground: its two ends, their strength, when they were made */
typedef struct { float last[3], from[3], side[2], dir[2], end[2], ts, tl, ss, sl, acc; int open, run; uint32_t slot, sn; wx_seg_t sg[WX_SEG]; } wx_wheel_t;   /* run: a piece has begun; slot: where it is drawn, ~0 not (another
                                          * wheel's mark lies there); from / side / ts / ss its start, last / end / tl / sl its end so far; sg: the wheel's last pieces, sn the one that grows */
static struct { uint32_t car, seq; wx_wheel_t w[4]; } g_wxs[WX_KEEP];
static float *g_wt_vb, *g_wp_vb;
static float g_wp_t[WP_ALL]; static uint32_t g_wp_tail;   /* when each speck was made; the oldest that still flies */
static double g_wx_t;                    /* the effects' clock, seconds; stands in the pause */
static uint32_t g_wt_at[2], g_wp_at, g_wp_v, g_wx_mode, g_wx_rnd = 1u, g_wt_n, g_wp_n;
static double g_wt_new = -1.0e9, g_wp_new = -1.0e9;   /* when the last piece / drop was made */
static float wx_rnd(void) { g_wx_rnd = g_wx_rnd * 1664525u + 1013904223u; return (float)(g_wx_rnd >> 16) / 65536.0f; }
static void wt_dead(float *q, unsigned n, unsigned k) { for (unsigned i = 0; i < n * 6u; ++i) for (unsigned j = 0; j < k; ++j) q[i * k + j] = j == 3u ? -1.0e9f : 0.0f; }
/* one piece of a strip: from a (its half-width vector na, made at ta) to b (nb, tb) */
static void wt_put(uint32_t slot, const float *a, const float *na, float ta, const float *b, const float *nb, float tb, float sa, float sb)
{
    const float *const e[2] = { a, b }, *const w[2] = { na, nb }; const float t[2] = { ta, tb };
    static const uint8_t k[6] = { 0, 1, 2, 2, 1, 3 };
    float v[36];
    for (unsigned i = 0; i < 6u; ++i) {
        const unsigned j = k[i] >> 1; const float g = k[i] & 1u ? 1.0f : -1.0f;
        float *o = v + i * 6u;
        o[0] = e[j][0] + g * w[j][0]; o[1] = e[j][1]; o[2] = e[j][2] + g * w[j][1]; o[3] = t[j]; o[4] = g; o[5] = j ? sb : sa;
    }
    memcpy(g_wt_vb + (size_t)slot * 36u, v, sizeof v);
}
/* ONE LINE, ONE MARK. Driving straight the rear wheels run in the front ones' marks, reversing the front ones in the rear ones': whoever comes second there leaves none, or the line would come out
 * twice as dark. 1 = a mark of this car's wheel on the same side (or its own, driven the other way) lies under p and is as strong as a new one; 0 from 0.20 m beside it. The front and rear wheels of
 * the game's cars run up to 0.10 m apart */
static float wx_under(const wx_wheel_t *w, const wx_wheel_t *o, const float *p, const float *d, float life, float fade)
{
    const float T = (float)g_wx_t; float c = 0.0f;
    for (unsigned k = 0; k < 2u; ++k) for (unsigned i = 0; i < WX_SEG; ++i) {
        const wx_seg_t *const s = &(k ? w : o)->sg[i];
        const float ex = s->b[0] - s->a[0], ez = s->b[1] - s->a[1], x = p[0] - s->a[0], z = p[2] - s->a[1], l = ex * ex + ez * ez;
        if (!(l > 1.0e-4f) || (k && ex * d[0] + ez * d[2] >= 0.0f)) continue;
        float u = (x * ex + z * ez) / l; u = u < 0.0f ? 0.0f : u > 1.0f ? 1.0f : u;
        const float dx = x - ex * u, dz = z - ez * u, q = dx * dx + dz * dz;
        if (q >= 0.04f) continue;
        float a = (life - (T - (s->ta + (s->tb - s->ta) * u))) * fade; a = a < 0.0f ? 0.0f : a > 1.0f ? 1.0f : a;
        const float f = (0.20f - sqrtf(q)) * 10.0f; a *= (s->sa + (s->sb - s->sa) * u) * (f > 1.0f ? 1.0f : f);
        if (a > c) c = a;
    }
    return c;
}
/* o: this car's other wheel on this side. rt: NULL for a rear wheel; a front one throws its specks out to its side (x, z: away from the car), not under the car. fly: 0 = no specks (the camera sits in this car) */
static void wx_wheel(wx_wheel_t *w, const wx_wheel_t *o, const float *p, const float *v, const float *rt, int fly, int me, float slip, int snow, unsigned kind, float dt)
{
    const float T = (float)g_wx_t, half = 0.12f;
    float d[3]; for (unsigned k = 0; k < 3u; ++k) d[k] = p[k] - w->last[k];
    const float step = sqrtf(d[0] * d[0] + d[2] * d[2]);
    if (w->open && !(step < 5.0f && fabsf(d[1]) < 2.0f)) w->open = 0;            /* moved by the game, not driven */
    if (!w->open) {
        if (w->slot != ~0u) w->sn++;
        w->open = 1; w->run = 0; w->slot = ~0u; w->acc = 0.0f; w->ts = w->tl = T; w->ss = w->sl = 1.0f; w->side[0] = w->side[1] = w->dir[0] = w->dir[1] = 0.0f;
        memcpy(w->from, p, 12); memcpy(w->last, p, 12);
        return;
    }
    /* the mark */
    const float s = step > 0.001f ? 1.0f - wx_under(w, o, p, d, snow ? 90.0f : 3.0f, snow ? 0.05f : 0.5f) : w->sl;
    if (w->slot != ~0u && fabsf(s - w->sl) > 0.3f) {                             /* onto the other wheel's mark, or off it: this piece stays as it is, a short one takes the change */
        memcpy(w->from, w->last, 12); memcpy(w->side, w->end, sizeof w->side); w->ts = w->tl; w->ss = w->sl; w->run = 0; w->slot = ~0u; w->sn++;
    }
    const float ex = p[0] - w->from[0], ez = p[2] - w->from[2], len = sqrtf(ex * ex + ez * ez);
    if (len > 0.2f) {
        const float ux = ex / len, uz = ez / len, nb[2] = { -uz * half, ux * half };
        if (!w->run) {
            w->run = 1; w->dir[0] = ux; w->dir[1] = uz;
            if (w->side[0] * nb[0] + w->side[1] * nb[1] <= 0.0f) {               /* a first piece, or turned back: a straight start */
                memcpy(w->side, nb, sizeof nb); w->ss = 1.0f - wx_under(w, o, w->from, d, snow ? 90.0f : 3.0f, snow ? 0.05f : 0.5f);
            }
        }
        if (w->slot == ~0u && (w->ss > 0.02f || s > 0.02f)) {
            const unsigned r = me ? 0u : 1u, base = me ? 0u : WT_ME, n = me ? WT_ME : WT_ALL - WT_ME;
            w->slot = base + g_wt_at[r]++ % n;
        }
        const int drawn = w->slot != ~0u;
        if (drawn) {
            wt_put(w->slot, w->from, w->side, w->ts, p, nb, T, w->ss, s);
            wx_seg_t *const g = &w->sg[w->sn % WX_SEG];
            g->a[0] = w->from[0]; g->a[1] = w->from[2]; g->b[0] = p[0]; g->b[1] = p[2]; g->sa = w->ss; g->sb = s; g->ta = w->ts; g->tb = T;
            memcpy(w->end, nb, sizeof nb);
            g_wt_new = g_wx_t;
        }
        const float turn = step > 0.02f ? (d[0] * w->dir[0] + d[2] * w->dir[1]) / step : 1.0f;
        if (len > 2.5f || (len > 0.45f && (turn < 0.9975f || !drawn || fabsf(s - w->ss) > 0.3f))) {   /* 4 degrees: the next piece begins here, with this end's width vector: no gap */
            memcpy(w->from, p, 12); memcpy(w->side, nb, sizeof nb); w->ts = T; w->ss = s; w->run = 0; w->slot = ~0u; w->sn += (uint32_t)drawn;
        }
    }
    w->sl = s; w->tl = T;
    /* the spray: by the way driven, more where water stands (a fixed pattern of the ground) and with slip */
    const float sp = sqrtf(v[0] * v[0] + v[2] * v[2]);
    if (dt > 0.0f && sp > 2.0f && fly) {
        float kn = k_wp[snow][kind].n, ku = k_wp[snow][kind].up, ks = k_wp[snow][kind].side, kb = k_wp[snow][kind].back, kz = 7.99f;
        if (snow && kind == 1u) {                                 /* B of the snow: fewer, lower, smaller ones when slow */
            float q = (sp - WP_SLOW) / (WP_FAST - WP_SLOW); q = q < 0.0f ? 0.0f : q > 1.0f ? 1.0f : q; q = q * q * (3.0f - 2.0f * q);
            kn = k_wp[1][0].n + (kn - k_wp[1][0].n) * q; ku = k_wp[1][0].up + (ku - k_wp[1][0].up) * q; ks = k_wp[1][0].side + (ks - k_wp[1][0].side) * q; kb = k_wp[1][0].back + (kb - k_wp[1][0].back) * q;
            kz = 4.0f + 3.99f * q;
        }
        if (rt) kn *= k_wf[kind];
        const float f = sp > 30.0f ? 30.0f : sp, is = 1.0f / sp;
        const int pud = !snow && cloud_hash((unsigned)(int)floorf(p[0] * 0.25f), (unsigned)(int)floorf(p[2] * 0.25f), 7u) > 0.86f;
        w->acc += dt * (f > 16.0f ? 16.0f : f) * kn * (pud ? 1.5f : 1.0f) * (slip > 0.25f ? 1.3f : 1.0f) * (me ? 1.0f : 0.18f);
        if (w->acc > 80.0f) w->acc = 80.0f;
        for (; w->acc >= 1.0f; w->acc -= 1.0f) {                  /* from the back of the tyre, across its width (lt) */
            const float r = wx_rnd(), back = 0.85f - kb * wx_rnd(), j = wx_rnd(), m = wx_rnd(), k = 4.0f * floorf(wx_rnd() * kz);
            const float sd = (rt ? 0.35f + 0.65f * j : j - 0.5f) * ks, lt = rt ? 0.12f + 0.06f * m : (m - 0.5f) * 0.20f, sx = rt ? rt[0] : v[2] * is, sz = rt ? rt[1] : -v[0] * is;   /* a front wheel: from its outer face, outwards */
            const float pt[4] = { w->last[0] + d[0] * r - v[0] * is * 0.22f + sx * lt, w->last[1] + d[1] * r + 0.04f + 0.2f * wx_rnd(), w->last[2] + d[2] * r - v[2] * is * 0.22f + sz * lt, T - dt * (1.0f - r) };
            const float vt[3] = { v[0] * back + sx * sd, ku * (0.25f + 0.75f * wx_rnd()) * (0.55f + f / 40.0f) * (pud ? 1.3f : 1.0f), v[2] * back + sz * sd };
            static const float cn[6] = { 0.0f, 1.0f, 2.0f, 2.0f, 1.0f, 3.0f };
            float q[48];
            for (unsigned i = 0; i < 6u; ++i) { memcpy(q + i * 8u, pt, 16); memcpy(q + i * 8u + 4u, vt, 12); q[i * 8u + 7u] = cn[i] + k; }
            g_wp_t[g_wp_at % WP_ALL] = T;
            memcpy(g_wp_vb + (size_t)(g_wp_at++ % WP_ALL) * 48u, q, sizeof q);
            g_wp_new = g_wx_t; g_wp_n++;
        }
    }
    memcpy(w->last, p, 12);
}
static void wx_attr(unsigned i, int n, int stride, uintptr_t off) { glEnableVertexAttribArray(i); glVertexAttribPointer(i, n, GL_FLOAT, GL_FALSE, stride, (const void *)off); }
/* CARS IN THE WET ROAD (gxm102, 12-24, GPU-58, research/gpu_carmirror_1224; the user's ask, ADD96 BA417 6). The ground reads the small copy (wet_copy) by the mirrored direction alone: right for far
 * things, wrong for a car standing on it. Here: for each car of the look with four wheels on the ground, the one or two upright faces of its box that the camera sees. A mirrored ray from the ground
 * meets a face at P, and P's place in the copy is the answer: ground -> face -> copy is a projection, so a flat piece of ground with (u, v, w) at its four corners reads it exactly. The copy is the
 * last frame's picture, so P is taken where the car and the camera were then. One draw, rain only; nothing is read from the game that the look at the wheels does not read */
#define CM_H 1.35f                       /* the box: as high as this, this far out of the wheels' points to the side and along; by hand, for every car */
#define CM_SIDE 0.12f
#define CM_LONG 0.85f
static const char k_cm_vs[] =
    "void main(float4 a : POSITION, float4 b : TEXCOORD0, float2 c : TEXCOORD1, out float4 opos : POSITION, out float4 oq : TEXCOORD0, out float2 oe : TEXCOORD1)\n"
    "{ opos = a; oq = b; oe = c; }\n";
static const char k_cm_fs[] =                                     /* what the ground showed there goes by half: a car stands before the sky. Soft at the ends, the top, and the lowest 0.2 m (the gap under the body) */
    "float4 main(float4 oq : TEXCOORD0, float2 oe : TEXCOORD1, uniform sampler2D tex) : COLOR\n"
    "{\n"
    "    float k = oq.w * saturate(8.0 - 8.0 * abs(oe.x)) * saturate(6.0 * oe.y) * saturate(2.5 - 2.5 * oe.y);\n"
    "    return float4(tex2D(tex, oq.xy / max(oq.z, 0.001)).rgb * k, k * 0.5);\n"
    "}\n";
static uint32_t g_cm_faces, g_cm_us, g_cm_un;                     /* for the 5 s line */
static void cm_clip(const float *p, float *o)
{
    const float d[3] = { p[0] - g_view.eye[0], p[1] - g_view.eye[1], p[2] - g_view.eye[2] };
    for (unsigned j = 0; j < 4u; ++j) o[j] = d[0] * g_view.m[0][j] + d[1] * g_view.m[1][j] + d[2] * g_view.m[2][j] + g_view.m[3][j];
}
static void car_mirror(const wx_rec_t *r)
{
    typedef struct { uint32_t car; float q[4][2][3]; } was_t;     /* a car's box corners in the picture: u, v, w */
    static was_t was[2][WX_CARS]; static unsigned k_, wn[2]; static uint32_t seq_; static float *vb; static unsigned vi; static GLuint prog; static GLint ut = -1; static int bad;
    if (bad || !dpl_car_mirror || r->mode != 1u || g_wet_bad || !g_wet_tex || !g_wet_has) { wn[0] = wn[1] = 0u; return; }
    if (!prog) {
        static fxsh_t sh;
        if (!fx_shaders(&sh, k_cm_vs, k_cm_fs, "CARS IN THE WET ROAD")) { wn[0] = wn[1] = 0u; return; }   /* port */
        const GLuint v = compile(GL_CG_VERTEX_SHADER_EXT, k_cm_vs, "car mirror vs"), f = compile(GL_CG_FRAGMENT_SHADER_EXT, k_cm_fs, "car mirror fs");
        vb = v && f ? (float *)gpu_alloc(4u * WX_CARS * 2u * 240u) : NULL;     /* a ring of 4 frames */
        if (!vb) { bad = 1; RLOG("[fail] CARS IN THE WET ROAD: none (shaders %u %u, corners %s)\n", v, f, v && f ? "not allocated" : "not tried"); return; }
        prog = glCreateProgram(); glAttachShader(prog, v); glAttachShader(prog, f); glBindAttribLocation(prog, 0, "a"); glBindAttribLocation(prog, 1, "b"); glBindAttribLocation(prog, 2, "c"); glLinkProgram(prog);
        ut = glGetUniformLocation(prog, "tex"); if (ut < 0) RLOG("[fail] CARS IN THE WET ROAD: the shader has no uniform tex\n");
        RLOG("CARS IN THE WET ROAD (gxm102): at most %u cars, one draw\n", WX_CARS);
    }
    static uint32_t calls; const uint64_t t0 = (++calls & 31u) == 0u ? sceKernelGetProcessTimeWide() : 0u;
    if (r->seq - seq_ > 2u) wn[0] = wn[1] = 0u;                    /* a gap: the copy is not the frame before this one */
    seq_ = r->seq;
    was_t *const now = was[k_ ^= 1u], *const old = was[k_ ^ 1u]; const unsigned on_ = wn[k_ ^ 1u]; unsigned nn = 0, nf = 0;
    float *const base = vb + (size_t)(vi++ & 3u) * (WX_CARS * 2u * 60u);
    for (uint32_t i = 0; i < r->n && i < WX_CARS; ++i) {
        const wx_car_t *c = &r->c[i];
        if (c->on != 15u) continue;
        float f[3], s[3], u[3], g[4][3], lf = 0.0f, ls = 0.0f;
        for (unsigned j = 0; j < 3u; ++j) { f[j] = c->p[2][j] + c->p[3][j] - c->p[0][j] - c->p[1][j]; s[j] = c->p[1][j] + c->p[3][j] - c->p[0][j] - c->p[2][j]; lf += f[j] * f[j]; ls += s[j] * s[j]; }
        if (!(lf > 1.0f && ls > 0.5f)) continue;
        lf = 1.0f / sqrtf(lf); ls = 1.0f / sqrtf(ls); for (unsigned j = 0; j < 3u; ++j) { f[j] *= lf; s[j] *= ls; }
        u[0] = f[1] * s[2] - f[2] * s[1]; u[1] = f[2] * s[0] - f[0] * s[2]; u[2] = f[0] * s[1] - f[1] * s[0];
        if (!(u[1] > 0.7f)) continue;
        for (unsigned j = 0; j < 3u; ++j) {                        /* rear left, rear right, front right, front left */
            g[0][j] = c->p[0][j] - s[j] * CM_SIDE - f[j] * CM_LONG; g[1][j] = c->p[1][j] + s[j] * CM_SIDE - f[j] * CM_LONG;
            g[2][j] = c->p[3][j] + s[j] * CM_SIDE + f[j] * CM_LONG; g[3][j] = c->p[2][j] - s[j] * CM_SIDE + f[j] * CM_LONG;
        }
        was_t *const w = &now[nn++]; w->car = c->car;
        for (unsigned a = 0; a < 4u; ++a) for (unsigned b = 0; b < 2u; ++b) {
            float q[3], h[4]; for (unsigned j = 0; j < 3u; ++j) q[j] = g[a][j] + u[j] * CM_H * (float)b;
            cm_clip(q, h); w->q[a][b][0] = 0.5f * (h[0] + h[3]); w->q[a][b][1] = 0.5f * (h[3] - h[1]); w->q[a][b][2] = h[3];
        }
        const was_t *o = NULL; for (unsigned a = 0; a < on_; ++a) if (old[a].car == c->car) o = &old[a];
        if (!o) continue;
        float e[4][3], he = 0.0f; unsigned see = 0;
        for (unsigned a = 0; a < 4u; ++a) for (unsigned j = 0; j < 3u; ++j) e[a][j] = g_view.eye[j] - g[a][j];
        for (unsigned j = 0; j < 3u; ++j) he += e[0][j] * u[j];
        if (!(he > 0.3f)) continue;
        for (unsigned a = 0; a < 4u; ++a) {                        /* back, right, front, left */
            const float *const nrm = a & 1u ? s : f; const float d = e[a][0] * nrm[0] + e[a][1] * nrm[1] + e[a][2] * nrm[2];
            if ((a == 1u || a == 2u ? d : -d) > 0.15f) see |= 1u << a;
        }
        const float t = he / (he + CM_H);                          /* the eye's ray to the mirrored top edge meets the ground here; also 1 / the projection's scale there */
        for (unsigned a = 0; a < 4u; ++a) {
            if (!(see >> a & 1u) || nf >= WX_CARS * 2u) continue;  /* from outside at most two faces a car are seen */
            const unsigned b = (a + 1u) & 3u, ab[2] = { a, b }; int ok = 1; float v[4][10];
            for (unsigned k = 0; k < 4u && ok; ++k) {              /* k: bit 0 the end, bit 1 the top edge */
                const unsigned m = ab[k & 1u], top = k >> 1; float p[3], h[4], x = 0.0f, tn;
                for (unsigned j = 0; j < 3u; ++j) p[j] = (top ? g_view.eye[j] - (e[m][j] + u[j] * CM_H) * t : g[m][j]) + 0.02f * u[j];
                for (unsigned j = 0; j < 3u; ++j) { const float z = g_view.eye[j] - p[j]; x += z * z; }
                cm_clip(p, h);
                const float sc = top ? t : 1.0f, *const q = o->q[m][top];
                if (!(h[3] > 0.3f && q[2] > 0.3f)) { ok = 0; break; }
                tn = he / sqrtf(x > he * he + 0.01f ? x - he * he : 0.01f);
                float fr = 1.1f - 1.2f * tn, fd = 2.0f - h[3] * 0.03f; fr = fr < 0.0f ? 0.0f : fr > 1.0f ? 1.0f : fr; fd = fd < 0.0f ? 0.0f : fd > 1.0f ? 1.0f : fd;
                v[k][0] = h[0]; v[k][1] = h[1]; v[k][2] = h[2] + g_view.m[3][2] * 0.012f; v[k][3] = h[3];
                v[k][4] = q[0] * sc; v[k][5] = q[1] * sc; v[k][6] = q[2] * sc; v[k][7] = 0.9f * fr * fd;
                v[k][8] = k & 1u ? (see >> b & 1u ? 0.0f : 1.0f) : (see >> ((a + 3u) & 3u) & 1u ? 0.0f : -1.0f); v[k][9] = (float)top;
            }
            if (!ok) continue;
            static const uint8_t ix[6] = { 0, 1, 2, 2, 1, 3 };
            for (unsigned k = 0; k < 6u; ++k) memcpy(base + (size_t)nf * 60u + k * 10u, v[ix[k]], 40);
            nf++;
        }
    }
    wn[k_] = nn;
    if (nf) {
        rstate_t st = g_view.st;
        st.blend = 1; st.bsrc = GL_ONE; st.bdst = GL_ONE_MINUS_SRC_ALPHA; st.beq = GL_FUNC_ADD;
        st.depth = 1; st.dfunc = GL_LEQUAL; st.dmask = 0; st.cmask = 0x00010101u; st.cull = 0; st.stencil = 0; st.po = 0;
        gs_invalidate();
        state_apply(&st);
        glUseProgram(prog);
        glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, g_wet_tex); if (ut >= 0) glUniform1i(ut, 0);
        glBindBuffer(GL_ARRAY_BUFFER, g_vbo_attr[0]);
        vglBufferData(GL_ARRAY_BUFFER, base);
        wx_attr(0u, 4, 40, 0u); wx_attr(1u, 4, 40, 16u); wx_attr(2u, 2, 40, 32u);
        glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(nf * 6u));
        glDisableVertexAttribArray(1); glDisableVertexAttribArray(2);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        gs_invalidate();
        g_cm_faces += nf;
    }
    if (t0) { g_cm_us += (uint32_t)(sceKernelGetProcessTimeWide() - t0); g_cm_un++; }
}
/* the marks, then the spray; from exec_rain with this frame's camera, before the streaks */
static void wheel_exec(const wx_rec_t *r)
{
    static GLuint pt, pp; static GLint ut[7], up[9]; static int bad; static uint64_t last; static float eye0[3], cv[3];
    static const char *const nt[7] = { "m0", "m1", "m2", "m3", "ey", "lf", "col" }, *const np[9] = { "m0", "m1", "m2", "m3", "ey", "sp", "sz", "col", "cv" };
    memcpy(g_wx_eye, g_view.eye, sizeof g_wx_eye);
    car_mirror(r);                            /* gxm102: under the marks */
    const uint64_t now = sceKernelGetProcessTimeWide();
    float dt = last ? (float)(now - last) * 1.0e-6f : 0.0f;
    last = now; if (dt > 0.1f) dt = 0.1f; if (r->paused) dt = 0.0f;
    if (bad || !dpl_wheel_fx) return;
    if (!pt) {
        static fxsh_t sh[2];
        const int t_ = fx_shaders(&sh[0], k_wt_vs, k_wt_fs, "WHEEL TRACKS"), p_ = fx_shaders(&sh[1], k_wp_vs, k_wp_fs, "WHEEL SPRAY");   /* port: both asked for at once */
        if (!t_ || !p_) return;
        const GLuint v = compile(GL_CG_VERTEX_SHADER_EXT, k_wt_vs, "wheel marks vs"), f = compile(GL_CG_FRAGMENT_SHADER_EXT, k_wt_fs, "wheel marks fs");
        const GLuint v2 = compile(GL_CG_VERTEX_SHADER_EXT, k_wp_vs, "wheel spray vs"), f2 = compile(GL_CG_FRAGMENT_SHADER_EXT, k_wp_fs, "wheel spray fs");
        if (v && f && v2 && f2) { g_wt_vb = (float *)gpu_alloc(WT_ALL * 144u); g_wp_vb = (float *)gpu_alloc(WP_ALL * 192u); }
        if (!g_wt_vb || !g_wp_vb) { bad = 1; RLOG("[fail] WHEEL SPRAY + TRACKS: none (shaders %u %u %u %u, corners %s)\n", v, f, v2, f2, v && f && v2 && f2 ? "not allocated" : "not tried"); return; }
        pt = glCreateProgram(); glAttachShader(pt, v); glAttachShader(pt, f); glBindAttribLocation(pt, 0, "a"); glBindAttribLocation(pt, 1, "b"); glLinkProgram(pt);
        pp = glCreateProgram(); glAttachShader(pp, v2); glAttachShader(pp, f2); glBindAttribLocation(pp, 0, "a"); glBindAttribLocation(pp, 1, "b"); glLinkProgram(pp);
        for (unsigned i = 0; i < 7u; ++i) { ut[i] = glGetUniformLocation(pt, nt[i]); if (ut[i] < 0) RLOG("[fail] WHEEL SPRAY + TRACKS: the marks' shader has no uniform %s\n", nt[i]); }
        for (unsigned i = 0; i < 9u; ++i) { up[i] = glGetUniformLocation(pp, np[i]); if (up[i] < 0) RLOG("[fail] WHEEL SPRAY + TRACKS: the spray's shader has no uniform %s\n", np[i]); }
        wt_dead(g_wt_vb, WT_ALL, 6u); wt_dead(g_wp_vb, WP_ALL, 8u);
        RLOG("WHEEL SPRAY + TRACKS (gxm101, four wheels): %u mark pieces, %u specks, %u KB\n", WT_ALL, WP_ALL, (WT_ALL * 144u + WP_ALL * 192u) / 1024u);
    }
    if (r->mode != g_wx_mode) {                                   /* rain's marks are not snow's */
        g_wx_mode = r->mode; g_wp_tail = g_wp_at; memset(g_wxs, 0, sizeof g_wxs); g_wt_new = g_wp_new = -1.0e9;
        wt_dead(g_wt_vb, WT_ALL, 6u); wt_dead(g_wp_vb, WP_ALL, 8u);
    }
    const int snow = r->mode == 2u, kr = snow ? dpl_splash_snow : dpl_splash_rain;
    const unsigned kind = kr < 0 || kr > 2 ? 1u : (unsigned)kr;   /* the row, live */
    g_wx_t += dt;
    if (dt > 0.004f) {                                            /* the camera's speed, as the streaks take it; a cut has none */
        float mv = 0.0f; for (unsigned i = 0; i < 3u; ++i) mv += fabsf(g_view.eye[i] - eye0[i]);
        for (unsigned i = 0; i < 3u; ++i) { const float s = mv < 12.0f ? (g_view.eye[i] - eye0[i]) / dt : 0.0f; cv[i] += (s - cv[i]) * 0.5f; eye0[i] = g_view.eye[i]; }
    }
    if (dt > 0.0f) for (uint32_t i = 0; i < r->n && i < WX_CARS; ++i) {
        const wx_car_t *c = &r->c[i];
        unsigned k = 0, old = 0;
        for (; k < WX_KEEP && g_wxs[k].car != c->car; ++k) if (r->seq - g_wxs[k].seq > r->seq - g_wxs[old].seq) old = k;
        if (k == WX_KEEP) { k = old; memset(&g_wxs[k], 0, sizeof g_wxs[k]); g_wxs[k].car = c->car; }
        else if (r->seq - g_wxs[k].seq > 8u) for (unsigned w = 0; w < 4u; ++w) g_wxs[k].w[w].open = 0;
        g_wxs[k].seq = r->seq;
        /* out of the car to its right, from the front wheels, or the rear ones; none known: no specks from the front */
        float rt[2] = { 0.0f, 0.0f };
        for (unsigned w = 0; w < 4u; w += 2u) if ((c->on >> w & 3u) == 3u) { const float x = c->p[w + 1u][0] - c->p[w][0], z = c->p[w + 1u][2] - c->p[w][2], l = sqrtf(x * x + z * z); if (l > 0.3f) { rt[0] = x / l; rt[1] = z / l; } }
        for (unsigned w = 0; w < 4u; ++w) {
            const float side[2] = { w & 1u ? rt[0] : -rt[0], w & 1u ? rt[1] : -rt[1] };
            const float ox = g_view.eye[0] - c->p[w][0], oy = g_view.eye[1] - c->p[w][1], oz = g_view.eye[2] - c->p[w][2];
            const float ol = ox * side[0] + oz * side[1];         /* how far out of the car the camera is, from this wheel */
            const int fly = w < 2u || ((rt[0] != 0.0f || rt[1] != 0.0f) && !(c->me && oy < 2.5f && ox * ox + oz * oz < 9.0f && ol > -2.3f && ol < 0.4f));   /* 0: the camera sits in the player's car or at its front: a front wheel's specks would cross the picture */
            if (c->on >> w & 1u) wx_wheel(&g_wxs[k].w[w], &g_wxs[k].w[w ^ 2u], c->p[w], c->v[w], w < 2u ? NULL : side, fly, (int)c->me, c->slip, snow, kind, dt);
            else g_wxs[k].w[w].open = 0;
        }
    }
    const float T = (float)g_wx_t, *g = g_view.fog, life = snow ? 90.0f : 3.0f, plife = k_wp[snow][kind].life;
    const int dt_ = g_wx_t - g_wt_new < life, dp_ = g_wx_t - g_wp_new < plife;
    if (!dt_ && !dp_) return;
    rstate_t st = g_view.st;
    st.blend = 1; st.bsrc = GL_SRC_ALPHA; st.bdst = GL_ONE_MINUS_SRC_ALPHA; st.beq = GL_FUNC_ADD;
    st.depth = 1; st.dfunc = GL_LEQUAL; st.dmask = 0; st.cmask = 0x00010101u; st.cull = 0; st.stencil = 0; st.po = 0;
    gs_invalidate();
    state_apply(&st);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo_attr[0]);
    if (dt_) {
        glUseProgram(pt);
        for (unsigned i = 0; i < 4u; ++i) glUniform4f(ut[i], g_view.m[i][0], g_view.m[i][1], g_view.m[i][2], g_view.m[i][3]);
        glUniform4f(ut[4], g_view.eye[0], g_view.eye[1], g_view.eye[2], T);
        glUniform4f(ut[5], snow ? 0.05f : 0.5f, life, snow ? 0.22f : 0.35f, 0.02f);
        if (snow) glUniform4f(ut[6], 0.0f, 0.0f, 0.0f, 1.0f);   /* black at 0.22 = the snow itself times 0.78: slightly darker snow at every level, by day and by night (BA418) */
        else glUniform4f(ut[6], g[0] * 0.25f, g[1] * 0.25f, g[2] * 0.25f, 1.0f);
        vglBufferData(GL_ARRAY_BUFFER, g_wt_vb);
        wx_attr(0u, 4, 24, 0u); wx_attr(1u, 2, 24, 16u);
        glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(WT_ALL * 6u));
        g_wt_n++;
    }
    if (dp_) {
        float py = 0.0f;                                          /* what a metre up is in the picture, before the division */
        for (unsigned i = 0; i < 3u; ++i) py += g_view.m[i][1] * g_view.m[i][1];
        glUseProgram(pp);
        for (unsigned i = 0; i < 4u; ++i) glUniform4f(up[i], g_view.m[i][0], g_view.m[i][1], g_view.m[i][2], g_view.m[i][3]);
        glUniform4f(up[4], g_view.eye[0], g_view.eye[1], g_view.eye[2], T);
        glUniform4f(up[5], 0.0f, sqrtf(py), plife, k_wp[snow][kind].g);
        glUniform4f(up[6], k_wp[snow][kind].r, k_wp[snow][kind].al, k_wp[snow][kind].ex, 0.0f);
        glUniform4f(up[8], cv[0], cv[1], cv[2], 0.0f);
        const float nf = 0.70f + 0.45f * g[0] < 0.95f ? 0.70f + 0.45f * g[0] : 0.95f;       /* light in the dark too, as the lamps' glint on water */
        if (snow) glUniform4f(up[7], 0.96f * nf, 0.98f * nf, 1.03f * nf, 1.0f); else glUniform4f(up[7], 0.85f * nf, 0.90f * nf, 0.95f * nf, 1.0f);
        if (g_wp_at - g_wp_tail > WP_ALL) g_wp_tail = g_wp_at - WP_ALL;
        while (g_wp_tail != g_wp_at && !(T - g_wp_t[g_wp_tail % WP_ALL] < plife + 0.1f)) g_wp_tail++;   /* + 0.1: a speck is made up to a frame before its frame's time */
        uint32_t at = g_wp_tail % WP_ALL, n = g_wp_at - g_wp_tail;
        if (at + n > WP_ALL) { at = 0u; n = WP_ALL; }             /* round the ring's end: all of it, still one draw */
        vglBufferData(GL_ARRAY_BUFFER, g_wp_vb);
        wx_attr(0u, 4, 32, at * 192u); wx_attr(1u, 4, 32, at * 192u + 16u);
        if (n) glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(n * 6u));
        g_wp_v += n;
    }
    glDisableVertexAttribArray(1);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    gs_invalidate();
}
#endif
#undef WHEEL_PART
