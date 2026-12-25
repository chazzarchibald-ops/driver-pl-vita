/* dpl_m6_hudev_hle.c - HUD EVENTS NATIVE (M6, 2026-12-22; ADD96 BA336 5, row 5 of CANDIDATES_R475): six functions under the per-tick HUD pass 0xBE620 ->
 * 0x1C9DD0, which turns the world's action markers and the map's markers into HUD events and moves the HUD's gauge and digits.
 *   0xBC820   the marker tree's walk (0xBC320, 0xBB490, 0xBB360, 0xBB7E0 -> 0x262000, 0x9E240, 0xBEB00, 0x1D86D0, 0x1D8270, 0x10E020 -> 0x111EE0)
 *   0xBF990   one map marker's event (0x132DC0, the same text lookup, 0x26CAFC x 3)
 *   0x10E020  an event to the HUD (0x111EE0)
 *   0x110BC0  the gauge's 2 x 20 segments set (0x1101F0 x 40, 0x110150 x n)      0x110340  the segments' fade, one step (0x110260 x 40)
 *   0x1112C0  one five-digit counter's step
 * NO ROWS, NO REGEN (BA341): with `int dpl_hudev_nat` on (default 0, menu HUD EVENTS NATIVE) the step 0x1C9DD0 (dpl_lod_tick60rows2_hle.c) calls dpl_hudev_BC820 and
 * the copies of the other callers (dpl_m6_hudevc_hle.c), which call the natives; off, and for every other caller of the six, the lifts run as before.
 * dpl_hudev_n: 0 walks, 1 map markers, 2 events, 3 gauge sets, 4 gauge steps, 5 digits, 6 given back to the lift, 7 pieces run as lifts.
 * EXACT in guest memory but for two things: the dead stack is not written, and an event's words that the original leaves unset (its frame's old stack
 * bytes, copied into the HUD's queue) are 0 here. Registers eax, ecx, edx, xmm0-7 and the flags are left as they were; ebx, esi, edi, ebp, esp exact.
 * No pause in here: the loops are short (the sound callback may come at the next back edge outside).
 * GIVEN BACK, before anything is written: an object that is not in one run of host memory. RUN AS LIFTS, in place: the distance test 0xBB3A0, a text
 * lookup through other classes than the two known, the shape handler 0x10D8E0, 0x10D3E0 and the gauge's two virtual calls. */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#include "xv_icall.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

#if defined(XH_HARNESS)
int dpl_hudev_nat = 0;
#else
int dpl_hudev_nat = 1;   /* R475: on by default on the Vita; the PC tests start at 0 */
#endif
uint32_t dpl_hudev_n[8];
#if defined(XH_HARNESS) && !defined(HE_SLIP)
extern int dpl_hudev_slip;   /* the harness's planted faults (tests/t_lod_hudev.c, XH_HE_SLIP=n) */
#define HE_SLIP dpl_hudev_slip
#endif
#ifndef HE_SLIP
#define HE_SLIP 0
#endif
#if defined(XH_HARNESS)
void (*dpl_hudev_evhook)(xctx *c);   /* the tests' look at an event on its way in (tests/t_lod_hudev.c) */
#define HE_EVHOOK(c) do { if (dpl_hudev_evhook) dpl_hudev_evhook(c); } while (0)
#else
#define HE_EVHOOK(c) ((void)0)
#endif
#define HE_NOHOOK(c) ((void)0)
void f_000BB3A0(xctx *c); void f_000BB7E0(xctx *c); void f_000BCD80(xctx *c); void f_0010D3E0(xctx *c); void f_0010D8E0(xctx *c);
void f_000BC820(xctx *c); void f_000BF990(xctx *c); void f_0010E020(xctx *c); void f_00110BC0(xctx *c); void f_00110340(xctx *c); void f_001112C0(xctx *c);
typedef uint32_t __attribute__((may_alias)) u32a;
typedef float __attribute__((may_alias)) f32a;

enum { KEYS = 0x339A2Cu, STRS = 0x339934u, NO_TEXT = 0x2F22D0u, ONE = 0x2FCB3Cu, ZERO = 0x2FCB38u };

/* the host address of [a, a + n), or 0 */
static inline uint8_t *he_run(xctx *restrict c, uint32_t a, uint32_t n) { const dpl_view v = dpl_view_map_t(DPL_XPT(c), a, n); (void)c; return (a & 3u) ? NULL : v.h; }
#define HE_STORED(h, a, n) do { for (uint32_t q_ = 0; q_ < (n); q_ += 4u) DPL_STAMP((h) + q_, (a) + q_); } while (0)   /* (nothing in a release build) */

/* ---- the text of a key: 0x9E240 (its slot, six of them) and 0x1D86D0 -> 0x1D8270 (the string in the slot's table). 0: not these classes ------------- */
typedef struct { const u32a *slots; uint32_t strs; } he_text;
static int he_text_open(xctx *restrict c, he_text *t)
{
    DPL_LOCAL_BASES(c);
    const uint32_t o = X_IMG32(KEYS); const uint8_t *h = he_run(c, o, 0x6Cu);
    t->strs = X_IMG32(STRS); t->slots = (const u32a *)(h + 0xCu);
    return h && X_M32(X_M32(o) + 0x14u) == 0x9E240u && X_M32(X_M32(t->strs) + 0x10u) == 0x1D86D0u;
}
static int he_text_of(xctx *restrict c, const he_text *t, uint32_t d, uint32_t *text)
{
    DPL_LOCAL_BASES(c);
    const uint32_t key = X_M32(d + 8u) & 0xFFFFu; const u32a *s = t->slots; uint32_t slot;
    *text = 0;
    for (uint32_t i = 0; ; s += 4) { if (*s == key) { slot = s[1]; break; } if (++i == 6u) return 1; }
    if (slot == 0xFFFFFFFFu) return 1;
    const uint32_t tab = X_M32(t->strs + 4u + slot * 4u), id = X_M32(d);
    if (X_M32(X_M32(tab) + 0x14u) != 0x1D8270u) return 0;
    *text = NO_TEXT;
    if (id < X_M32(tab + 0x14u)) { const uint32_t r = X_M32(X_M32(tab + 0x10u) + id * 4u); if (r) *text = r; }
    return 1;
}

/* ---- 0x111EE0 for the kinds other than 0, 1 and 2 ------------------------------------------------------------------------------------------------- */
static inline void he_append(xctx *restrict c, uint32_t q, const uint32_t *ev)
{
    DPL_LOCAL_BASES(c);
    const uint32_t n = X_M32(q + 0x624u);
    if ((int32_t)n < (HE_SLIP == 1 ? 0x1F : 0x20)) { x_guest_write(q + 0x30u + n * 0x2Cu, ev, 44); X_W32(q + 0x624u) = n + 1u; }
}

/* ---- 0xBC820 -> 0xBC320 --------------------------------------------------------------------------------------------------------------------------- */
typedef struct { uint32_t mgr, held, q; int text; he_text t; } he_walk;
static __attribute__((noinline)) uint32_t he_lift(xctx *restrict c, void (*f)(xctx *), uint32_t self, const uint32_t *arg, uint32_t ret)   /* a lifted thiscall at this depth */
{
    DPL_LOCAL_BASES(c);
    const uint32_t sp = c->r[4];
    if (arg) X_PUSH32(*arg);
    X_PUSH32(ret); c->r[1] = self; f(c); c->r[4] = sp; ++dpl_hudev_n[7];
    return c->r[0];
}
static int he_idle(xctx *restrict c, const he_walk *w, uint32_t node)          /* 0xBB490, 0xBB360, 0xBB3A0: may this marker show? */
{
    DPL_LOCAL_BASES(c);
    for (uint32_t p = X_IMG32(0x30BC68u); p != 0x30BC64u; p = X_M32(p + 4u)) if (X_M32(p + 8u) == node) return 0;
    if (__builtin_expect(!w->held, 1)) return 1;
    for (uint32_t i = 0; i != w->held; ++i) if (X_M32(w->mgr + 0x18u + 4u * i) == node) return 0;
    return (he_lift(c, f_000BB3A0, w->mgr, &node, 0xBC394u) & 0xFFu) != 0;
}
static void he_tree(xctx *restrict c, uint32_t node, const he_walk *w)
{
    DPL_LOCAL_BASES(c);
    do {
        uint32_t tmp[0x1F]; const u32a *N;
        if (__builtin_expect((node & 0xFFFu) <= 0x1000u - 0x7Cu, 1)) N = (const u32a *)X_G(node); else { x_guest_read(tmp, node, 0x7Cu); N = tmp; }
        if (N[0]) he_tree(c, N[0], w);
        const uint32_t next = N[1];
        if (N[0x1C] & 1u) {
            const uint32_t def = N[0x1E];
            if (X_M32(def + 4u) == 1u && he_idle(c, w, node)) {
                const uint32_t kind = N[0x18]; uint32_t ev[11];
                ev[0] = N[0x14]; ev[1] = N[0x15]; ev[2] = N[0x16]; ev[3] = N[0x17]; ev[4] = 0;
                if (kind == 2u || kind == 3u) {
                    ev[5] = kind + 6u; ev[6] = 0; ev[7] = N[0x1D]; ev[8] = X_M32(def);
                    if (N[0x1A] && !(w->text && he_text_of(c, &w->t, N[0x1A], &ev[6]))) ev[6] = he_lift(c, f_000BB7E0, node, NULL, 0xBC3F0u);
                } else { ev[5] = kind == 5u ? 0xCu : 7u; ev[6] = ev[7] = ev[8] = 0; }
                ev[9] = ev[10] = HE_SLIP == 8 ? 1u : 0u;                          /* (the reader tests bytes of both: the original sets those bytes 0) */
                if (HE_SLIP == 2 && kind == 3u) ev[5] = 8u;
                he_append(c, w->q, ev);
            }
        }
        node = next;
    } while (node);
}
static int he_bc820(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t s = c->r[1], i = X_M32(s + 0x14u);
    if (i) {
        const uint32_t root = X_M32(X_M32(s + i * 4u));
        if (root) {
            he_walk w; w.mgr = X_IMG32(0x32BBB4u); w.held = X_M32(w.mgr + 0x28u); w.text = he_text_open(c, &w.t);
            w.q = X_M32(X_IMG32(0x339B08u) + 0x32Cu) + 0x2Cu;
            he_tree(c, root, &w);
        }
    }
    c->r[4] += 4u; return 1;
}

 
static inline uint8_t he_ftol8(double v)                                        /* 0x26CAFC, its low byte */
{
    return (uint8_t)(v > -2147483649.0 && v < 2147483648.0 ? (uint32_t)(int32_t)v : v > -9223372036854775808.0 && v < 9223372036854775808.0 ? (uint32_t)(int64_t)v : 0u);
}
static int he_bf990(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t sp = c->r[4], ev = DPL_SM32(sp + 4u), m = DPL_SM32(sp + 8u); const uint8_t *mh = he_run(c, m, 0x48u); uint8_t *eh = he_run(c, ev, 44u);
    if (!mh || !eh) return 0;
    const u32a *M = (const u32a *)mh; const f32a *F = (const f32a *)mh; u32a *e = (u32a *)eh;
    if (M[5]) {
        uint32_t text = 0;
        if (M[4]) { he_text t; if (!he_text_open(c, &t) || !he_text_of(c, &t, M[4], &text)) return 0; }
        x_guest_read(eh, M[5] + 0x40u, 16); e[4] = 0; e[6] = text;
        uint32_t t = 7u, k = 0;
        switch (M[8]) {
        case 2u: t = 0xBu; break;  case 0xBu: t = 0xAu; break;
        case 3u: k = 5u; break;  case 5u: k = 1u; break;  case 6u: k = 8u; break;  case 0xAu: k = 2u; break;  case 0xDu: k = 4u; break;  case 0xFu: k = 7u; break;
        default: break;
        }
        e[5] = t;
        if (t == 7u) {
            const double q = X_MF32(0x2EA8B0u);
            e[7] = HE_SLIP == 3 && k == 8u ? 5u : k; eh[0x25] = mh[0x2C];
            eh[0x20] = he_ftol8((double)F[0] * q); eh[0x21] = he_ftol8((double)F[1] * q); eh[0x22] = he_ftol8((double)F[2] * q);
            eh[0x23] = 0xFF; eh[0x24] = mh[0x3C];
        }
        HE_STORED(eh, ev, 44u);
    }
    c->r[4] = sp + 12u; return 1;
}

 
static int he_10e020(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t s = c->r[1], sp = c->r[4], evp = DPL_SM32(sp + 4u), q = s + 0x2Cu; uint32_t ev[11]; int shape = 0;
    x_guest_read(ev, evp, 44);
    switch (ev[5]) {
    case 0: goto done;
    case 1:
        X_W32(s + 0x748u) = X_M32(s + 0x66Cu); x_guest_write(s + 0x65Cu, ev, 44);
        he_lift(c, f_0010D3E0, s, NULL, 0x10E061u);
        x_guest_read(ev, s + 0x65Cu, 44);
        if (ev[5] == 1u) x_guest_write(q + 0x5B0u, ev, 44);
        else if (ev[5] == 2u) x_guest_write(q + 0x5DCu, ev, 44);
        else if (ev[5]) he_append(c, q, ev);
        goto done;
    case 2: x_guest_write(s + 0x688u, ev, 44); if (HE_SLIP != 4) x_guest_write(q + 0x5DCu, ev, 44); goto done;
    case 3: case 4: shape = (ev[8] & 0xFF00u) != 0; break;
    case 7: shape = (ev[9] & 0xFF00u) != 0; break;
    case 0xD: shape = (ev[8] & 0xFFu) != 0; break;
    default: break;
    }
    if (shape) {
        he_lift(c, f_0010D8E0, s, &evp, 0x10E0B0u); x_guest_read(ev, evp, 44);
        if (ev[5] == 0u) goto done;
        if (ev[5] <= 2u) { x_guest_write(q + (ev[5] == 1u ? 0x5B0u : 0x5DCu), ev, 44); goto done; }
    }
    he_append(c, q, ev);
done:
    c->r[4] = sp + 8u; return 1;
}

/* ---- the gauge: 2 x 20 segments of 2Ch bytes at +14h and +384h --------------------------------------------------------------------------------------- */
typedef struct { uint32_t tgt, a[4], b[4]; float t; uint8_t live, pad[3]; } __attribute__((may_alias)) he_seg;
_Static_assert(sizeof(he_seg) == 0x2C, "segment");
#define SEGS(c, s) ((he_seg *)he_run((c), (s) + 0x14u, 2u * 20u * 0x2Cu))
static inline void seg_clear(xctx *restrict c, he_seg *f)                                                          /* 0x1101F0 */
{
    DPL_LOCAL_BASES(c);
    const uint32_t g = f->tgt;
    if (!g || !f->live) return;
    x_guest_read(f->a, g, 16); memset(f->b, 0, 16); f->t = 0.0f; f->live = 0;
}
static void seg_start(xctx *restrict c, he_seg *f, uint32_t n, uint32_t r, uint32_t gr, uint32_t al)               /* n x 0x110150(the colour, the colour, 1.0f) */
{
    DPL_LOCAL_BASES(c);
    const uint32_t col[4] = { r, gr, 0, al };
    for (; n; --n, ++f) {
        const uint32_t g = f->tgt;
        if (!g) continue;
        memcpy(f->a, col, 16); memcpy(f->b, col, 16);
        f->t = -1.0f; X_W8(g + 0x60u) = 1; x_guest_write(g, col, 16); f->live = 1;
    }
}
static inline void seg_step(xctx *restrict c, he_seg *f, float one, float dt)                                      /* 0x110260 */
{
    DPL_LOCAL_BASES(c);
    const uint32_t g = f->tgt;
    if (!g) return;
    float t = f->t, o[4]; const f32a *a = (const f32a *)f->a, *b = (const f32a *)f->b;
    if (t > one) t = one; else if (0.0f > t) t = 0.0f;
    const float u = one - t;
    o[0] = b[0] * t + a[0] * u; o[1] = a[1] * u + b[1] * t; o[2] = a[2] * u + b[2] * t; o[3] = a[3] * u + b[3] * t;
    x_guest_write(g, o, 16);
    f->t = f->t + (HE_SLIP == 5 ? 0.0f : dt);
}
static int he_110340(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t s = c->r[1]; he_seg *f = SEGS(c, s);
    if (!f) return 0;
    const float one = X_MF32(ONE), dt = X_MF32(0x2FCB94u);
    for (int i = 0; i < 20; ++i) { seg_step(c, f + i, one, dt); seg_step(c, f + 20 + i, one, dt); }
    HE_STORED((uint8_t *)f, s + 0x14u, 40u * 0x2Cu);
    c->r[4] += 4u; return 1;
}
static uint32_t seg_count(xctx *restrict c, float v)                             /* how many of the 20 segments; the low byte, as the original keeps it */
{
    DPL_LOCAL_BASES(c);
    const float one = X_MF32(ONE);
    if (one == v) return 0x14u;
    if (!(v > X_MF32(ZERO))) return 0;
    return he_ftol8((double)v * (double)X_MF32(0x2FCC00u) + (double)one);
}
static int he_110bc0(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t s = c->r[1], sp = c->r[4]; he_seg *f = SEGS(c, s);
    if (!f) return 0;
    const float p2 = DPL_SMF32(sp + 4u), p3 = DPL_SMF32(sp + 8u), p4 = DPL_SMF32(sp + 12u); const uint8_t on = DPL_SM8(sp + 16u);
    const uint32_t n6 = seg_count(c, p2), n5 = seg_count(c, p3), n7 = seg_count(c, p4);
    if (n5 > 20u || n6 > 20u || n7 > 20u) return 0;                              /* (past the segments: the body) */
    for (int i = 0; i < 20; ++i) { seg_clear(c, f + i); seg_clear(c, f + 20 + i); }
    const uint32_t one = X_IMG32(ONE), lo = X_IMG32(0x2E953Cu), bar = X_M32(s + 0x10u);
    if (on) {
        seg_start(c, f + 20, n5, one, 0, lo);
        if (bar) X_W32(bar + 0xCu) = lo;
        if (p2 > 0.0f) seg_start(c, f, n6, one, 0, one); else seg_start(c, f, n7, one, one, one);
    } else {
        if (bar) X_W32(bar + 0xCu) = one;
        if (p3 > 0.0f) {                                                         /* the player's car, through two virtual calls, at the original's depth */
            seg_start(c, f + 20, n5, one, 0, one);
            const uint32_t bx = c->r[3], bp = c->r[5], si = c->r[6], di = c->r[7]; uint32_t r;
            c->r[4] = sp - 4u - 0x48u - 12u; c->r[5] = sp - 4u; ++dpl_hudev_n[7];
            c->r[1] = X_IMG32(0x339BA8u); X_PUSH32(0u); X_PUSH32(0x110F6Bu); f_000BCD80(c);
            r = c->r[0]; X_PUSH32(sp + 16u); c->r[1] = r;
            { uint32_t t_ = X_M32(X_M32(r) + 0x3Cu); X_PUSH32(0x110F76u); xv_call(c, t_); }
            r = X_M32(c->r[0]); X_PUSH32(sp + 4u); c->r[1] = r;
            { uint32_t t_ = X_M32(X_M32(r) + 0x118u); X_PUSH32(0x110F84u); xv_call(c, t_); }
            r = X_M32(c->r[0]); c->r[3] = bx; c->r[5] = bp; c->r[6] = si; c->r[7] = di;
            if (r) seg_start(c, f, n6, one, 0, one);
        } else seg_start(c, f + 20, n7, one, HE_SLIP == 6 ? 0 : one, one);
    }
    HE_STORED((uint8_t *)f, s + 0x14u, 40u * 0x2Cu);
    c->r[4] = sp + 20u; return 1;
}

/* ---- 0x1112C0 the rolling digits --------------------------------------------------------------------------------------------------------------------- */
static inline int32_t cvtt(float f) { return f >= -2147483648.0f && f < 2147483648.0f ? (int32_t)f : (int32_t)0x80000000u; }
static inline void digit(xctx *restrict c, uint32_t t, float d, float kx, float kw, float kh)
{
    DPL_LOCAL_BASES(c);
    if (!t) return;
    const int32_t i = cvtt(d); float o[4];
    o[0] = (float)(int32_t)((uint32_t)i * 11u) * kx; o[2] = o[0] + kw; o[1] = kh - (d - (float)i) * kh; o[3] = o[1] + kh;
    x_guest_write(t + 0x20u, o, 16);
}
static int he_1112c0(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t s = c->r[1]; uint8_t *h = he_run(c, s, 0x34u);
    if (!h) return 0;
    const u32a *S = (const u32a *)h; f32a *F = (f32a *)h; float x = F[6]; const float to = F[7];
    if (to > x) { x = F[8] + x; if (x > to) x = to; }
    else if (x > to) { x = x - F[9]; if (to > x) x = to; }
    if (F[10] > x) x = F[10]; else if (x > F[11]) x = F[11];
    F[6] = x; DPL_STAMP(h + 0x18u, s + 0x18u);
    float fr = F[12] * x; const int32_t i = cvtt(fr); fr = fr - (float)i;
    const int32_t i1 = i / 10;
    float d0 = (float)(i - i1 * 10), d1 = (float)(i1 % 10), d2 = (float)(i / 100 % 10), d3 = (float)(i / 1000 % 10), d4 = (float)(i / 10000 % 10);
    if (fr >= X_MF32(ZERO)) {
        const float n = X_MF32(0x2E8AACu);
        if (d0 >= n) { if (d1 >= n) { if (d2 >= n) { if (d3 >= n) d4 = fr + d4; d3 = fr + d3; } d2 = fr + d2; } d1 = fr + d1; }
        d0 = fr + d0;
    }
    if (HE_SLIP == 7) d0 = (float)cvtt(d0);
    const float kx = X_MF32(0x2FCBB8u), kw = X_MF32(0x2F22F8u), kh = X_MF32(0x2FCB54u);
    digit(c, S[1], d4, kx, kw, kh); digit(c, S[2], d3, kx, kw, kh); digit(c, S[3], d2, kx, kw, kh); digit(c, S[4], d1, kx, kw, kh); digit(c, S[5], d0, kx, kw, kh);
    c->r[4] += 4u; return 1;
}

/* ---- the entries: the native, or the lift when it gives the call back (nothing written yet) ---------------------------------------------------------- */
#define HE_ENTRY(ADDR, SHORT, fn, k, hook) \
    void dpl_hudev_##SHORT(xctx *restrict c); void dpl_hudev_##SHORT(xctx *restrict c) \
    { hook(c); if (__builtin_expect(fn(c), 1)) ++dpl_hudev_n[k]; else { ++dpl_hudev_n[6]; f_##ADDR(c); } }
HE_ENTRY(000BC820, BC820, he_bc820, 0, HE_NOHOOK)
HE_ENTRY(000BF990, BF990, he_bf990, 1, HE_NOHOOK)
HE_ENTRY(0010E020, 10E020, he_10e020, 2, HE_EVHOOK)
HE_ENTRY(00110BC0, 110BC0, he_110bc0, 3, HE_NOHOOK)
HE_ENTRY(00110340, 110340, he_110340, 4, HE_NOHOOK)
HE_ENTRY(001112C0, 1112C0, he_1112c0, 5, HE_NOHOOK)
