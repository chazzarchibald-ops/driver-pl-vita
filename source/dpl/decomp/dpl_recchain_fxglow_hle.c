/* LIGHT GLOWS NATIVE (recchain RC-28, 2026-12-23). 0x120480, the street lights' and signals' glows of one view, by hand:
 *   0x11F130  has the camera moved half a unit, or a second passed: only then the two vertex buffers are made again
 *   0x11F4E0  kind 3 / 4 lights within 60: their glow models' triangles (0x9E550 the model, 0x11EB90 its box against the view, 0x11EF90)
 *   0x11F9D0  kind 4 lights within 200: one quad each, turned to the camera (0x11EE90 a corner, 0x75B70 / 0x3F440 a row to length 1, 0x553D0, 0x11F020 the fade)
 *   0x94A00 -> 0x9C610 / 0x9C490 / 0x9C410  the lights near a point out of each map piece's tree, in the tree's order; 0x11F290 / 0x11F360 the list they go in;
 *   0x95000 / 0x951E0  a light's place / kind unpacked
 * `int dpl_fxglow_native` (menu LIGHT GLOWS NATIVE; 1 on the Vita, 0 in the PC tests). Needs -Wl,--wrap=f_00120480 at the link (every caller is in another code_*.c).
 * Exact: the same vertices (written once; +10h / +14h of a quad's corner left alone, as the original does), the same buffer lock / unlock, view test and draw
 * calls in the same order with the same arguments at the same esp; the draws themselves (0x1201A0, 0x120380) are the original's. SSE steps in float in the original's operand order, x87 steps in double, rounded where the
 * original stores. A corner is place +- (w * row0 +- h * row1): the products are exact in double, so the four signs share them.
 * NOT written (rulings BA324 4 / BA326 3): the frames' scratch words, ecx / edx, xmm, x87 slots popped. The constants are the image's read-only words. */
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#if defined(XH_HARNESS)
int dpl_fxglow_native = 0;
#else
int dpl_fxglow_native = 1;   /* on by default on the Vita (= the menu row's default); the PC tests start at 0 */
#endif
uint32_t dpl_fxglow_n[6];          /* with the switch on: calls, buffers made again, lights drawn as a quad, light models drawn, models out of view, lists that ran full */
#if defined(XH_HARNESS)
int xh_fxglow_mut; uint32_t xh_fxglow_br[32];   /* (the tests' planted faults; which branches a case took) */
#define FG_MUT(n) (xh_fxglow_mut == (n))
#define FG_BR(n) (++xh_fxglow_br[n])
void xh_fxglow_1201A0(xctx *c), xh_fxglow_120380(xctx *c);   /* (the tests' stand-ins for the draws) */
#define f_001201A0 xh_fxglow_1201A0
#define f_00120380 xh_fxglow_120380
#else
#if defined(FG_FAULT)               /* (a planted fault in the simulator's build) */
#define FG_MUT(n) ((n) == FG_FAULT)
#else
#define FG_MUT(n) 0
#endif
#define FG_BR(n) ((void)0)
#endif
#define FG_AI static inline __attribute__((always_inline))
#define FG_RARE(x) __builtin_expect(!!(x), 0)
FG_AI uint32_t fg_bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
#define FG_SF(a, f) (DPL_SW32(a) = fg_bits(f))

typedef struct { float x, y, z; } fg_v;
typedef struct { float x, y, z, w; } fg_v4;
typedef struct { uint32_t n, cap, mode, state; fg_v4 q; float r, r2; uint32_t *it; uint16_t *kind; } fg_list;      /* state: the light-state record of the last piece asked (0x11F290 +14h) */

/* a light's packed place (0x95000): two scales */
FG_AI fg_v fg_place(uint32_t a, uint32_t b, uint32_t d, uint32_t f)
{
    fg_v p;
    if (f & 8u) {
        const float k = 0x1.861862p-6f;
        FG_BR(0);
        p.x = (float)(int32_t)(a - 0x7E00u) * k; p.y = (float)(int32_t)(b - 0x7E00u) * k; p.z = (float)(int32_t)(d - 0x7E00u) * k;
    } else {
        const float k = 0x1.745d18p-5f;
        p.x = (float)(int32_t)(((b & 0x3000u) << 4 | a) - 0x1EF00u) * k; p.y = (float)(int32_t)((b & 0xFFFu) - 0x514u) * 0x1.3b13b2p-4f;
        p.z = (float)(int32_t)(((b & 0xC000u) << 2 | d) - 0x1EF00u) * k;
    }
    return p;
}
FG_AI fg_v fg_at(DPL_BASES_PARAMS, uint32_t i, uint32_t *w6)
{
    DPL_BASES_USED();
    if (__builtin_expect((i & 0xFFFu) <= 0xFF8u, 1)) { const xu16_u *h = (const xu16_u *)X_G(i); *w6 = h[3]; return fg_place(h[0], h[1], h[2], h[3]); }
    *w6 = X_M16(i + 6u); return fg_place(X_M16(i), X_M16(i + 2u), X_M16(i + 4u), *w6);
}
/* 0x951E0: 0 when its class has no kinds */
FG_AI uint32_t fg_kind(uint32_t w6)
{
    static const uint16_t base[16] = { 0, 101, 0, 301, 401, 0, 0, 0, 801, 0, 0, 1101, 0, 1301, 1401, 1501 };
    const uint32_t h = w6 >> 10; if (h > 15u || !base[h]) return 0;
    return base[h] + (w6 >> 4 & 0x3Fu);
}
FG_AI double fg_len4(const fg_v4 *q, fg_v p)      /* 0x3F440 of q - p, its root */
{
    const float x = q->x - p.x, y = q->y - p.y, z = q->z - p.z, w = q->w - 1.0f;
    return sqrt((((double)w * w + (double)z * z) + (double)y * y) + (double)x * x);
}
/* 0x11F360: no room: the new light takes the place of the last one that is further away */
static void __attribute__((noinline)) fg_full(DPL_BASES_PARAMS, fg_list *L, uint32_t i)
{
    DPL_BASES_USED();
    uint32_t w; const double d = (float)fg_len4(&L->q, fg_at(DPL_BASES, i, &w)); const uint32_t kd = fg_kind(w); uint32_t at = ~0u;
    ++dpl_fxglow_n[5]; FG_BR(1);
    for (uint32_t k = 0; k < L->n; ++k) if (fg_len4(&L->q, fg_at(DPL_BASES, L->it[k], &w)) > d) { at = k; if (FG_MUT(7)) break; }
    if (at != ~0u) { FG_BR(2); L->it[at] = i; L->kind[at] = (uint16_t)kd; }
}
/* 0x11F290: a light within reach */
FG_AI void fg_take(DPL_BASES_PARAMS, fg_list *L, uint32_t i, uint32_t w6)
{
    DPL_BASES_USED();
    const uint32_t kd = fg_kind(w6);
    if (L->mode == 4u) {
        const uint32_t key = (uint32_t)(uint16_t)(int8_t)X_M8(i + 0xAu) | (uint32_t)(uint16_t)(int8_t)X_M8(i + 0xBu) << 16;
        uint32_t s = L->state;
        if (!s || X_M32(s) != key) {                                      /* 0xC6C30 */
            const uint32_t M = X_IMG32(0x339A64u), end = M + 0x17C8u; s = 0;
            FG_BR(3);
            for (uint32_t n = X_M32(end + 4u); n != end; n = X_M32(n + 4u)) if (X_M32(n + 8u) == key) { s = n + 8u; break; }
            if (!s) FG_BR(4);
            L->state = s;
        }
        const uint32_t id = X_M16(i + 0xCu);
        if ((X_M32(s + (id >> 5) * 4u + 0x14u) >> (id & 31u)) & 1u) { FG_BR(5); if (!FG_MUT(1)) return; }        /* knocked down */
        if (kd == 404u || kd == 405u) { FG_BR(6); return; }
    }
    if (FG_RARE(L->n == L->cap)) { fg_full(DPL_BASES, L, i); return; }
    L->it[L->n] = i; L->kind[L->n] = (uint16_t)kd; ++L->n;
}
/* 0x9C490: the places [b, e) of st bytes, a tree in place: the middle one splits them at its x or z */
static void fg_tree(DPL_BASES_PARAMS, fg_list *L, uint32_t b, uint32_t e, uint32_t st)
{
    DPL_BASES_USED();
    uint32_t n = (e - b) / st;
    while (n) {
        const uint32_t h = n >> 1, m = b + h * st; uint32_t w6;
        const fg_v p = fg_at(DPL_BASES, m, &w6);
        {                                                                /* 0x9C410 */
            const float dx = p.x - L->q.x, dz = p.z - L->q.z, d2 = dz * dz + (dx * dx + 0.0f);
            if (L->r2 >= d2) fg_take(DPL_BASES, L, m, w6);
        }
        if (n <= 1u) return;
        const float v = w6 & 1u ? p.z : p.x, q = w6 & 1u ? L->q.z : L->q.x;
        const uint32_t hi = n - h - 1u;
        if (q > v) {
            if (hi) fg_tree(DPL_BASES, L, m + st, e, st);
            if (!(0.0f > (q - v) - L->r)) return;
            e = m; n = h;
        } else {
            fg_tree(DPL_BASES, L, b, m, st);
            if (!(0.0f > (v - q) - L->r)) return;
            b = m + st; n = hi;
        }
    }
}
/* 0x94A00: every map piece loaded whose box the reach touches */
static void __attribute__((noinline)) fg_near(DPL_BASES_PARAMS, fg_list *L)
{
    DPL_BASES_USED();
    static const uint8_t size[16] = { 8, 10, 8, 12, 18, 18, 8, 22, 16, 8, 8, 10, 12, 18, 18, 10 };
    const uint32_t P = X_IMG32(0x3399C8u), st = size[L->mode], end = P + 0x18u + 4u * X_M32(P + 0x40u);
    const float x = L->q.x, z = L->q.z, r = L->r;
    for (uint32_t a = P + 0x18u; a != end; a += 4u) {
        const uint32_t s = X_M32(a), b = X_M32(s + 4u);
        if (!b) continue;
        if (!(x + r > X_MF32(b + 0xCu)) || !(X_MF32(b + 0x14u) + X_MF32(b + 0xCu) > x - r)) continue;
        if (!(z + r > X_MF32(b + 0x10u)) || !(X_MF32(b + 0x18u) + X_MF32(b + 0x10u) > z - r)) continue;
        const uint32_t t = X_M32(b), lo = X_M32(t + 4u * L->mode), hi = X_M32(t + 4u * L->mode + 4u);
        if (lo != hi) fg_tree(DPL_BASES, L, lo, hi, st);
    }
}
/* 0x11F020: full strength up to far - 20, none at far */
FG_AI float fg_fade(const fg_v4 *q, fg_v p, float far, float k)
{
    const float x = p.x - q->x, z = p.z - q->z, d = (float)sqrt(((double)z * z + 0.0) + (double)x * x), near = far - 20.0f;
    if (near > d) return k;
    FG_BR(7);
    return (1.0f - (d - near) / (far - near)) * k;
}
FG_AI fg_v4 fg_camera(DPL_BASES_PARAMS)           /* 0x1C6420 / 0x1C6430: the view matrix's last row */
{
    DPL_BASES_USED();
    const uint32_t m = X_IMG32(0x339804u) + 0x70u; fg_v4 q;
    q.x = X_MF32(m); q.y = X_MF32(m + 4u); q.z = X_MF32(m + 8u); q.w = X_MF32(m + 0xCu);
    return q;
}
static uint32_t fg_lock(xctx *restrict c, DPL_BASES_PARAMS, uint32_t mesh, uint32_t ret)
{
    DPL_BASES_USED();
    const uint32_t vt = X_M32(mesh);
    c->r[1] = mesh; c->r[0] = vt; X_PUSH32(ret); xv_call(c, X_M32(vt + 8u));
    return c->r[0];
}
static void fg_unlock(xctx *restrict c, DPL_BASES_PARAMS, uint32_t mesh, uint32_t n, uint32_t ret)
{
    DPL_BASES_USED();
    const uint32_t vt = X_M32(mesh);
    X_PUSH32(n); X_PUSH32(0); c->r[1] = mesh; c->r[0] = vt; X_PUSH32(ret); xv_call(c, X_M32(vt + 0xCu));
}
typedef struct { double x, y, z; } fg_d3;
FG_AI fg_v fg_unit(float x, float y, float z, double ww)     /* 0x75B70 */
{
    const double k = 1.0 / sqrt(((ww + (double)z * z) + (double)y * y) + (double)x * x);
    return (fg_v){ (float)(k * x), (float)(k * y), (float)(k * z) };
}
/* 0x11F9D0(strength, width, height), esp at its return address: the quads; returns the vertices made */
static uint32_t fg_quads(xctx *restrict c, DPL_BASES_PARAMS, uint32_t G, uint32_t E, float power, float w, float h)
{
    DPL_BASES_USED();
    const uint32_t mesh = X_M32(G + 8u), esp = ((E - 4u - 8u) & ~15u) - 0x3B0u;
    c->r[4] = esp; const uint32_t vb = fg_lock(c, DPL_BASES, mesh, 0x11F9F8u); c->r[4] = esp;
    if (power == 0.0f) { FG_BR(8); return 0; }
    uint32_t it[126]; uint16_t kind[126];
    fg_list L; L.n = 0; L.cap = 126u; L.mode = 4u; L.state = 0; L.q = fg_camera(DPL_BASES); L.r = 200.0f; L.r2 = 200.0f * 200.0f; L.it = it; L.kind = kind;
    fg_near(DPL_BASES, &L);
    uint32_t n = 0, a = vb;
    for (uint32_t k = 0; k < L.n; ++k) {
        const uint32_t kd = kind[k]; uint32_t w6;
        if (kd == 403u) { FG_BR(9); continue; }
        fg_v p = fg_at(DPL_BASES, it[k], &w6);
        const float fade = fg_fade(&L.q, p, 200.0f, power);
        const float dx = L.q.x - p.x, dy = L.q.y - p.y, dz = L.q.z - p.z, dw = L.q.w - 1.0f;
        const double xx = (double)dx * dx, yy = (double)dy * dy, zz = (double)dz * dz;
        const double s = (double)0x1.333334p-2f / sqrt((zz + yy) + xx);     /* 0.3 towards the camera */
        p.x = (float)(s * dx) + p.x; p.y = (float)(s * dy) + p.y; p.z = (float)(s * dz) + p.z;
        const double l = 1.0 / sqrt((((double)dw * dw + zz) + yy) + xx);
        const float nx = (float)(l * dx), ny = (float)(l * dy), nz = (float)(l * dz);
        const fg_v r0 = fg_unit(nz * 1.0f - ny * 0.0f, 0.0f * nx - nz * 0.0f, ny * 0.0f - 1.0f * nx, 0.0);                    /* 0x553D0((0, 1, 0), n) */
        const fg_v r1 = fg_unit(r0.z * ny - r0.y * nz, nz * r0.x - r0.z * nx, r0.y * nx - ny * r0.x, 0.0);                    /* 0x553D0(n, r0) */
        const int small = kd == 406u || kd == 407u; if (small) FG_BR(10);
        const float sz = small && !FG_MUT(2) ? 1.0f : 4.0f;
        const double W = w * sz, H = h * sz;
        const double ax = W * r0.x, ay = W * r0.y, az = W * r0.z, bx = H * r1.x, by = H * r1.y, bz = H * r1.z;
        const double ux = ax + bx, uy = ay + by, uz = az + bz, vx = ax - bx, vy = ay - by, vz = az - bz, px = p.x, py = p.y, pz = p.z;
        const float f[4][3] = { { (float)(px - vx), (float)(py - vy), (float)(pz - vz) }, { (float)(px - ux), (float)(py - uy), (float)(pz - uz) },
                                { (float)(px + ux), (float)(py + uy), (float)(pz + uz) }, { (float)(px + vx), (float)(py + vy), (float)(pz + vz) } };
        for (uint32_t j = 0; j < 4u; ++j, a += 48u) {
            const float u = j & 2u ? 1.0f : 0.0f, v = (j & 1u) ^ (uint32_t)FG_MUT(3) ? 1.0f : 0.0f;
            if (__builtin_expect((a & 0xFFFu) <= 0xFD0u, 1)) {
                xf32_u *o = (xf32_u *)X_GW(a);
                o[0] = f[j][0]; o[1] = f[j][1]; o[2] = f[j][2]; o[3] = 1.0f; o[6] = u; o[7] = v; o[8] = 1.0f; o[9] = 1.0f; o[10] = 1.0f; o[11] = fade;
            } else {
                FG_BR(11);
                X_WF32(a) = f[j][0]; X_WF32(a + 4u) = f[j][1]; X_WF32(a + 8u) = f[j][2]; X_WF32(a + 0xCu) = 1.0f; X_WF32(a + 0x18u) = u; X_WF32(a + 0x1Cu) = v;
                X_WF32(a + 0x20u) = 1.0f; X_WF32(a + 0x24u) = 1.0f; X_WF32(a + 0x28u) = 1.0f; X_WF32(a + 0x2Cu) = fade;
            }
        }
        ++dpl_fxglow_n[2];
        if ((n += 4u) >= 0x1F8u) { FG_BR(12); break; }
    }
    if (n) fg_unlock(c, DPL_BASES, mesh, n, 0x120066u);
    return n;
}
/* 0x11F4E0(the view, the buffer, the kind, strength): the glow models */
static uint32_t fg_models(xctx *restrict c, DPL_BASES_PARAMS, uint32_t E, uint32_t view, uint32_t mesh, uint32_t mode, float power)
{
    DPL_BASES_USED();
    const uint32_t ebp = (E - 4u - 8u) & ~15u, esp = ebp - 0x1A0u;
    c->r[4] = esp; const uint32_t vb = fg_lock(c, DPL_BASES, mesh, 0x11F509u); c->r[4] = esp;
    if (power == 0.0f) { FG_BR(13); return 0; }
    uint32_t it[30]; uint16_t kind[30];
    fg_list L; L.n = 0; L.cap = 30u; L.mode = mode; L.state = 0; L.q = fg_camera(DPL_BASES); L.r = 60.0f; L.r2 = 60.0f * 60.0f; L.it = it; L.kind = kind;
    fg_near(DPL_BASES, &L);
    uint32_t n = 0;
    for (uint32_t k = 0; k < L.n; ++k) {
        const uint32_t i = it[k], ko = mode == 3u ? 8u : 0xAu, id = X_M16(i + (mode == 3u ? 0xAu : 0x10u));
        if (id == 0xFFFFu) { FG_BR(14); continue; }
        const uint32_t key = (uint32_t)(uint16_t)(int8_t)X_M8(i + ko) | (uint32_t)(uint16_t)(int8_t)X_M8(i + ko + 1u) << 16;
        uint32_t O = 0;
        {                                                                /* 0x9E550 */
            const uint32_t S = X_IMG32(0x339A04u) + 4u, m = X_M32(S + 0x24u);
            for (uint32_t q = 0; q < m; ++q) { const uint32_t o = X_M32(S + 4u * q), kp = X_M32(o + 8u); if (kp && X_M32(kp) == key) { O = o; break; } }
        }
        if (!O) { FG_BR(15); continue; }
        const uint32_t off = X_M32(X_M32(O + 0xCu) + 4u * id);
        if (!off) { FG_BR(16); continue; }
        const uint32_t D = X_M32(O + 4u) + off, tris = X_M32(D), V = D + 3u * (X_M32(D) + 4u);
        uint32_t w6; const fg_v p = fg_at(DPL_BASES, i, &w6); const float drop = X_MF32(D + 8u);
        float lo[3] = { 1e5f, 1e5f, 1e5f }, hi[3] = { -1e5f, -1e5f, -1e5f }; int8_t bx[504], bz[504]; float vx[504], vy[504], vz[504];
        const uint32_t nv = 3u * tris, keep = nv <= 504u;
        for (uint32_t j = 0; j < nv; ++j) {                              /* 0x11EB90 */
            const uint32_t q = V + 3u * X_M8(D + 0xCu + j); const int8_t b0 = (int8_t)X_M8(q), b1 = (int8_t)X_M8(q + 1u), b2 = (int8_t)X_M8(q + 2u);
            const float x = (float)b0 * 0x1.020408p-8f * 10.0f + p.x, y = (float)b1 * 0x1.020408p-8f * 10.0f + p.y - drop, z = (float)b2 * 0x1.020408p-8f * 10.0f + p.z;
            if (lo[0] > x) { lo[0] = x; }
            if (lo[1] > y) { lo[1] = y; }
            if (lo[2] > z) { lo[2] = z; }
            if (x > hi[0]) { hi[0] = x; }
            if (y > hi[1]) { hi[1] = y; }
            if (z > hi[2]) { hi[2] = z; }
            if (keep) { bx[j] = b0; bz[j] = b2; vx[j] = x; vy[j] = y; vz[j] = z; }
        }
        const uint32_t F = esp - 0x28u - 4u, box = F - 0xA0u, vt = X_M32(view);      /* 0x11EB90's frame: nine words of arguments, its return address, ebp */
        for (uint32_t j = 0; j < 8u; ++j) { const uint32_t b = box + 16u * j; FG_SF(b, j & 1u ? hi[0] : lo[0]); FG_SF(b + 4u, j & 2u ? hi[1] : lo[1]); FG_SF(b + 8u, j & 4u ? hi[2] : lo[2]); FG_SF(b + 12u, 1.0f); }
        c->r[4] = box - 8u; X_PUSH32(0xFFFFFFFFu); X_PUSH32(0); X_PUSH32(0); X_PUSH32(box);
        c->r[0] = box; c->r[1] = view; c->r[2] = vt; X_PUSH32(0x11EE87u); xv_call(c, X_M32(vt + 0x24u)); c->r[4] = esp;
        if (!(c->r[0] & 0xFFu)) { ++dpl_fxglow_n[4]; FG_BR(17); if (!FG_MUT(4)) continue; }
        const float fade = fg_fade(&L.q, p, 60.0f, power);
        float full = 254.0f, half = 127.0f;                              /* 0x11EF90 */
        if (mode == 3u) switch (kind[k]) { case 301u: full = 102.0f; half = 51.0f; FG_BR(18); break; case 302u: full = 178.0f; half = 89.0f; FG_BR(19); break; case 303u: FG_BR(20); break; default: full = 0.0f; half = 0.0f; FG_BR(21); }
        if (nv > 0x1F8u - n) { FG_BR(22); fg_unlock(c, DPL_BASES, mesh, n, 0x11F9C2u); return n; }
        if (!tris) { FG_BR(23); continue; }
        const float inv = 1.0f / full; uint32_t a = vb + 48u * n;
        for (uint32_t j = 0; j < nv; ++j, a += 48u) {
            const float u = ((float)bx[j] + half) * inv, v = ((float)bz[j] + half) * inv;
            if (__builtin_expect((a & 0xFFFu) <= 0xFD0u, 1)) {
                xf32_u *o = (xf32_u *)X_GW(a);
                o[0] = vx[j]; o[1] = vy[j]; o[2] = vz[j]; o[3] = 0.0f; o[4] = 1.0f; o[5] = 0.0f; o[6] = u; o[7] = FG_MUT(5) ? u : v; o[8] = 1.0f; o[9] = 1.0f; o[10] = 1.0f; o[11] = fade;
            } else {
                FG_BR(24);
                X_WF32(a) = vx[j]; X_WF32(a + 4u) = vy[j]; X_WF32(a + 8u) = vz[j]; X_WF32(a + 0xCu) = 0.0f; X_WF32(a + 0x10u) = 1.0f; X_WF32(a + 0x14u) = 0.0f;
                X_WF32(a + 0x18u) = u; X_WF32(a + 0x1Cu) = v; X_WF32(a + 0x20u) = 1.0f; X_WF32(a + 0x24u) = 1.0f; X_WF32(a + 0x28u) = 1.0f; X_WF32(a + 0x2Cu) = fade;
            }
        }
        n += nv; ++dpl_fxglow_n[3];
    }
    if (n) fg_unlock(c, DPL_BASES, mesh, n, 0x11F9A9u);
    return n;
}
/* 0x11F130 */
FG_AI int fg_moved(DPL_BASES_PARAMS, uint32_t G)
{
    DPL_BASES_USED();
    const fg_v4 q = fg_camera(DPL_BASES);
    const float x = q.x - X_MF32(G + 0x20u), y = q.y - X_MF32(G + 0x24u), z = q.z - X_MF32(G + 0x28u);
    if (sqrt(((double)z * z + (double)y * y) + (double)x * x) >= (FG_MUT(6) ? 0.75 : 0.5)) { X_WF32(G + 0x20u) = q.x; X_WF32(G + 0x24u) = q.y; X_WF32(G + 0x28u) = q.z; X_WF32(G + 0x2Cu) = q.w; FG_BR(25); return 1; }
    const float t = X_MF32(G + 0x48u);
    if (t - X_MF32(G + 0x30u) >= 1.0f) { X_WF32(G + 0x30u) = t; FG_BR(26); return 1; }
    FG_BR(27);
    return 0;
}
 
void dpl_fxglow_120480(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t E = c->r[4], G = c->r[1], view = DPL_SM32(E + 4u), esp = E - 0x10u;
    const uint32_t r3 = c->r[3], r5 = c->r[5], r6 = c->r[6], r7 = c->r[7];
    ++dpl_fxglow_n[0];
    c->r[5] = E - 4u; c->r[6] = G; c->r[7] = view;
    const int made = fg_moved(DPL_BASES, G);
    c->r[3] = (r3 & ~0xFFu) | (uint32_t)made;
    if (made) { ++dpl_fxglow_n[1]; const uint32_t n = fg_models(c, DPL_BASES, esp - 0x14u, view, X_M32(G + 4u), 4u, X_MF32(G + 0x10u)); X_W32(G + 0x38u) = n; }
#define FG_DRAW(count, mesh, last, fn, ret) if (X_M32(G + (count))) { c->r[4] = esp; X_PUSH32(last); X_PUSH32(X_M32(G + (mesh))); X_PUSH32(view); c->r[1] = G; X_PUSH32(ret); fn(c); }
    FG_DRAW(0x38u, 4u, 0u, f_00120380, 0x1204C0u)
    if (made) { const uint32_t n = fg_quads(c, DPL_BASES, G, esp - 0x10u, X_MF32(G + 0x10u), X_MF32(G + 0x14u), X_MF32(G + 0x18u)); X_W32(G + 0x3Cu) = n; }
    FG_DRAW(0x3Cu, 8u, X_M32(G + 0x1Cu), f_001201A0, 0x1204F1u)
    if (made) { const uint32_t n = fg_models(c, DPL_BASES, esp - 0x14u, view, X_M32(G), 3u, X_MF32(G + 0xCu)); X_W32(G + 0x34u) = n; }
    c->r[0] = 0;
    FG_DRAW(0x34u, 0u, 0u, f_001201A0, 0x12051Du)
    c->r[3] = r3; c->r[5] = r5; c->r[6] = r6; c->r[7] = r7; c->r[4] = E + 8u;
}
#if !defined(XH_HARNESS)
void __real_f_00120480(xctx *restrict c);
void __wrap_f_00120480(xctx *restrict c) { if (dpl_fxglow_native) dpl_fxglow_120480(c); else __real_f_00120480(c); }
#endif
