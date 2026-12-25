/* MEMBER ROWS (material 2026-12-14, MA-22, RULINGS_1211_ADD84): the constants of a draw that is not its run's first, made in one piece: params 0x257B3F and the commit
 * 0x264EE0 of the routines 265750 and 265ED0 (dpl_drawrun_hle.c calls it). `int dpl_member_rows = 1;` (menu MEMBER ROWS): 0 today's two calls, 1 on, 2 VERIFY.
 * TODAY  seven setters find their handles one by one, build a guest frame each, copy a value into the effect and set its dirty byte; the commit walks every entry of the
 *        effect for those bytes and stores the values word by word. HERE the run's handles are resolved once, at its second draw; a value goes to the effect's memory and to
 *        the registers; every dirty byte would end 0 again and is not touched.
 * EXACT  the guest's words (the effect's values, 31B864 / 868 / 86C / 870), the constant registers. NOT the dead stack and the scratch registers of the two calls (nothing reads
 *        them: MA-20). The arithmetic is today's, operation by operation. A NaN's payload may differ in memory, never in a register (there every NaN is 0).
 * REFUSED, nothing written, today's calls run: another fog block (it also sets a render state), an object with a handle or register range this does not know, an effect whose commit
 *        is held ([3F0EC4]), a source over a page's end, the D3D side's own refusals (xd3d_vsc_rows_open).
 * THE COMMIT is left out although 0x257BF7 runs in between: none of its functions can reach a setter of an effect or 0x264660 / 0x264A30, the writers of [3F0EC4].
 * 265ED0  its wrapper 0x258035 first sets a vector from two image constants and the view's matrix at +A0h, then calls 0x257B3F. Taken only with the view of the draw before: then both
 *        are what the draw before already sent, from the same memory.
 * 266290  (material 12-19; `int dpl_member_rows_proj`, default 1 on the Vita) the projected light: engine shaders 17h / 18h / 36h, the city's instances at night. Its wrapper 0x258158 first runs the block at
 *        +FCh (0x269171), which sends four values of the light [rec+84h]: a matrix (c0..c3), a number (c16), two pixel constants; then 0x257B3F. Taken only with the light of the draw before
 *        in the same run: then all four are already there, from the same memory. Its third call 0x25818A stays (its 0x264EC0 sets a texture, never an effect value).
 * 266DD0  (material 12-22, MA-39; `int dpl_member_rows_inst`, default 1 on the Vita) the lit instances with a colour block of their own (K = [rec+78h]). Its wrapper 0x2583A3: another K than [31B874] ->
 *        [31B868] = -1, so 0x257B3F sends the whole light again; then the block at +FCh (0x269546) sends (K0, K0, 0, 0). The reason for the resend is one pixel constant ([S+B0h]): the draw before's third
 *        call 0x2583FD may have put K's on it. Here the light's rows are sent once a run and light (`sent`: by this file, in this run; [31B868] still names it), the pixel constant at every draw that today
 *        sends it, by the same call in the same order. Its third call stays.
 * PAGE ENDS  with dpl_member_rows_inst on, for every routine: the record, the transform, the light and the instance light may lie over a page's end (read into a copy); off: such a draw is refused, as before. */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#include "dpl_mm44.h"
#include "dpl_member_rows.h"
#ifndef MR_MUT
#define MR_MUT 0                       /* the harness's planted faults */
#endif
#if defined(XH_HARNESS)
int dpl_member_rows = 0, dpl_member_rows_proj = 0, dpl_member_rows_inst = 0;
#else
int dpl_member_rows = 1;   /* the Vita: = the menu row's default 1 (12-15); the PC tests keep theirs and set it themselves */
int dpl_member_rows_proj = 1;   /* the Vita: = the menu row's default 1 (BA318, 12-19) */
int dpl_member_rows_inst = 1;   /* the Vita: = the menu row's default 1 (BA364, 12-22) */
#endif
uint32_t dpl_member_n[8];
uint32_t dpl_offload_view(xctx *restrict c, uint32_t ecx, uint32_t k);
void dpl_fx_psc(xctx *restrict c, uint32_t reg, uint32_t src, uint32_t ret);   /* dpl_effect_hle.c */
#if !defined(XH_HARNESS)
int  xd3d_vsc_rows_open(int shadow) __attribute__((weak));                                   /* GPU's, xita/recomp/kernel/xd3d_dpl.inc (gxm76); a port that lacks one of them refuses every draw, says so once and greys the menu row */
void xd3d_vsc_rows(uint32_t slot, const uint32_t *p, uint32_t n) __attribute__((weak));
void xd3d_vsc_rows_shadow(uint32_t slot, const uint32_t *p, uint32_t n) __attribute__((weak));
int  xd3d_vsc_rows_check(void) __attribute__((weak));
#define MR_LINKED (xd3d_vsc_rows_open && xd3d_vsc_rows && xd3d_vsc_rows_shadow && xd3d_vsc_rows_check)
#else
int (*xh_vsc_rows_open)(int shadow); void (*xh_vsc_rows)(uint32_t slot, const uint32_t *p, uint32_t n, int shadow); int (*xh_vsc_rows_check)(void);   /* the harness's stand-ins */
#define MR_LINKED (xh_vsc_rows_open && xh_vsc_rows && xh_vsc_rows_check)
#define xd3d_vsc_rows_open(s) xh_vsc_rows_open(s)
#define xd3d_vsc_rows(a, p, n) xh_vsc_rows((a), (p), (n), 0)
#define xd3d_vsc_rows_shadow(a, p, n) xh_vsc_rows((a), (p), (n), 1)
#define xd3d_vsc_rows_check() xh_vsc_rows_check()
#endif
#if !defined(XH_HARNESS) || defined(XH_AREA_MATERIAL)
extern int dpl_reflections_off, dpl_reflections_seen;   /* CAR REFLECTIONS (src/dpl_material_param_hle.c) */
#define MR_REFL_OFF dpl_reflections_off
#define MR_REFL_SAME (dpl_reflections_off == dpl_reflections_seen)
#else
#define MR_REFL_OFF 0
#define MR_REFL_SAME 1
#endif
void (*dpl_member_rows_log)(const char *line);   /* the port's logger (as dpl_f4_log): the [fail] line, once a run */
int dpl_member_rows_linked(void) { return MR_LINKED != 0; }   /* the menu row's test */
static __attribute__((noinline, cold)) int mr_missing(void)
{
    static int told;
    if (!told && dpl_member_rows_log) { told = 1; dpl_member_rows_log("[fail] MEMBER ROWS is on but xd3d_vsc_rows_open / _rows / _shadow / _check (gxm76) are not all in this build: every draw takes today's calls"); }
    return -1;
}
/* the handles, by where the shader object holds them */
enum { H_T20, H_WORLD, H_WVP, H_ZERO, H_IL0, H_IL1, H_IL2, H_C5, H_C2, H_A0, H_A1, H_F38, H_F1, H_LIGHT, H_L10, H_L70, H_L20, H_L30, H_L40, H_L50, H_L60, H_K, H_OWN };
static const uint16_t k_at[H_OWN] = { 0x7C, 0x74, 0x78, 0x80, 0xE0, 0xE4, 0xE8, 0xC4, 0xD0, 0xF4, 0xF8, 0x10, 0x14, 0x98, 0x9C, 0xA0, 0xA4, 0xA8, 0xAC, 0xB4, 0xB8, 0x104 };   /* (0x104: 266DD0 only) */
_Static_assert((int)H_OWN == MR_HANDLES, "MR_HANDLES");
#define ONE(a, n) (((a) & 0xFFFu) + (n) <= 0x1000u)
static inline __attribute__((always_inline)) int mr_handle(xctx *restrict c, uint32_t tbl, uint32_t h, uint32_t want, mr_entry *q, uint32_t map[7])
{
    DPL_LOCAL_BASES(c);
    if (h & 0xF0000000u) return 0;
    uint32_t e = tbl + (h << 6) - 0x40u, tmp[16]; const uint32_t *w;
    for (int k = 0;; ++k) {                                      /* (the entry, or the one its redirect names) */
        if (ONE(e, 0x40u)) w = (const uint32_t *)X_G(e); else { x_guest_read(tmp, e, 0x40u); w = tmp; }
        if (k || !w[0x34 / 4]) break;
        e = w[0x34 / 4];
    }
    const uint32_t dst = w[0x30 / 4], n = w[0x2C / 4], slot = w[0x28 / 4] + 0x60u;
    if (!dst || !n || n > 4u || slot >= 192u || slot + n > 192u || (dst & 3u) || !ONE(dst, n * 16u > want ? n * 16u : want)) return 0;
    const uint32_t k = slot >> 5, m = ((1u << n) - 1u) << (slot & 31u), m1 = (slot & 31u) + n > 32u ? (1u << ((slot & 31u) + n - 32u)) - 1u : 0u;
    if ((map[k] & m) || (map[k + 1u] & m1)) return 0;            /* (two handles on one register: the order would count) */
    map[k] |= m; map[k + 1u] |= m1;
    q->g = dst; q->v = (uint32_t *)X_G(dst); q->slot = (uint8_t)slot; q->n = (uint8_t)n;
    return 1;
}
/* the run's second draw: every handle of the object's parameter blocks. 1 known, -1 not */
static __attribute__((noinline)) int mr_resolve(xctx *restrict c, mr_run *o, uint32_t S, int own)
{
    DPL_LOCAL_BASES(c);
    static const uint8_t blk[7] = { 0x6C, 0x84, 0x90, 0xD8, 0xBC, 0xC8, 0xEC }; static const uint32_t fn[7] = { 0x26888Du, 0x268EA8u, 0x268B47u, 0x268CCDu, 0x268FA5u, 0x269024u, 0x268DF8u };
    uint32_t map[7] = { 0 }, Sh[0x118 / 4]; mr_entry x; const int last = own == MR_K_266DD0 ? H_OWN : H_K;
    x_guest_read(Sh, S, own >= MR_K_266290 ? 0x118u : 0x108u);                              /* (the object may lie over a page's end) */
#if defined(XV_COW_CHECK)
    if (xpt_ != (const uint32_t *)g_xpt) return -1;              /* (a context whose pages may move at a store: the pointers kept for the run would go stale) */
#endif
    const uint32_t cell = Sh[1], fx = X_M32(cell);
    for (int i = 0; i < 7; ++i) if (X_M32(Sh[blk[i] / 4u]) != fn[i] || Sh[blk[i] / 4u + 1u] != cell) return -1;
    const uint32_t tbl = X_M32(fx + 0xCu); o->fx = fx; o->light = 1; o->psl = 0; o->sent = 0; o->e[H_K].v = NULL;
    for (int i = 0; i < last; ++i) {
        const uint32_t h = Sh[k_at[i] / 4u], want = i == H_WORLD || i == H_WVP || i == H_C2 ? 64u : 16u; o->e[i].v = NULL; o->e[i].n = 0; o->e[i].id = (uint8_t)i;
        if (i == H_LIGHT && h && h == Sh[k_at[H_IL2] / 4u]) { o->e[i] = o->e[H_IL2]; continue; }   /* (one value set from two places: the later set wins, as today) */
        if (!h || mr_handle(c, tbl, h, want, &o->e[i], map)) continue;
        if (i < H_L10 || own == MR_K_266DD0) return -1;
        o->light = 0;                                            /* (a pixel constant among the light's: a change of light takes today's calls) */
    }
    if (own == MR_K_266DD0) {                                    /* (0x269546's block; the light's pixel constant; the third call's two are pixel constants: no row of theirs can lie on ours) */
        if (X_M32(Sh[0xFC / 4]) != 0x269546u || Sh[0x100 / 4] != cell || (Sh[0xB0 / 4] && !(Sh[0xB0 / 4] & 0x10000000u)) || (Sh[0x108 / 4] && !(Sh[0x108 / 4] & 0x10000000u)) || (Sh[0x110 / 4] && !(Sh[0x110 / 4] & 0x10000000u))) return -1;
        o->psl = Sh[0xB0 / 4]; return 1;
    }
    if (Sh[0xB0 / 4]) o->light = 0;                              /* (the light's vector with [2FCB54] in w: in the game always a pixel constant, so not written here) */
    if (own == MR_K_266290) {                                    /* (0x269171's four: the two rows on registers of their own, the two pixel constants not the light's) */
        if (X_M32(Sh[0xFC / 4]) != 0x269171u || Sh[0x100 / 4] != cell || !(Sh[0x110 / 4] & 0x10000000u) || !(Sh[0x114 / 4] & 0x10000000u)) return -1;
        for (int i = 0; i < H_K; ++i) if (Sh[k_at[i] / 4u] == Sh[0x110 / 4] || Sh[k_at[i] / 4u] == Sh[0x114 / 4]) return -1;
        if (Sh[0xB0 / 4] == Sh[0x110 / 4] || Sh[0xB0 / 4] == Sh[0x114 / 4] || !mr_handle(c, tbl, Sh[0x104 / 4], 64u, &x, map) || !mr_handle(c, tbl, Sh[0x10C / 4], 16u, &x, map)) return -1;
    } else if (own) for (uint32_t a = 0x100u; a <= 0x104u; a += 4u) { const uint32_t h = Sh[a / 4u]; if (h && !mr_handle(c, tbl, h, 16u, &x, map)) return -1; }   /* (0x258035's two: on registers of their own) */
    return 1;
}
static inline __attribute__((always_inline)) uint32_t quiet(uint32_t b) { return (b & 0x7F800000u) == 0x7F800000u && (b & 0x7FFFFFu) ? b | 0x400000u : b; }   /* a float through the x87 */
/* where a value goes: the effect's words (with the page's write mark), or VERIFY's copy */
static inline __attribute__((always_inline)) uint32_t *mr_dst(xctx *restrict c, mr_run *o, int h, uint32_t n, const int shadow)
{
    if (shadow) { (void)c; (void)n; return o->sh[h]; }
#if defined(XV_CHECK_GUEST_ADDRESS)
    DPL_LOCAL_BASES(c); return (uint32_t *)X_GWN(o->e[h].g, n);
#else
    (void)c; (void)n; DPL_STAMP((uint8_t *)o->e[h].v, o->e[h].g); return o->e[h].v;
#endif
}
static inline __attribute__((always_inline)) void cp4(uint32_t *d, const uint32_t *s) { const uint32_t a = s[0], b = s[1], e = s[2], f = s[3]; d[0] = a; d[1] = b; d[2] = e; d[3] = f; }
static inline __attribute__((always_inline)) void sp4(uint32_t *d, uint32_t a) { d[0] = a; d[1] = a; d[2] = a; d[3] = a; }
/* n bytes at a: in place inside one page, else copied to b (dpl_member_rows_inst) */
static __attribute__((noinline, cold)) const uint32_t *mr_far(uint32_t *b, uint32_t a, uint32_t n) { x_guest_read(b, a, n); return b; }
#define SRC(b, a, n) (__builtin_expect(ONE((a), (n)), 1) ? (const uint32_t *)X_G(a) : mr_far((b), (a), MR_MUT == 12 ? 0x1000u - ((a) & 0xFFFu) : (n)))
static inline __attribute__((always_inline)) int mr_do(xctx *restrict c, mr_run *o, uint32_t S, uint32_t rec, int own, const int shadow)
{
    DPL_LOCAL_BASES(c);
    if (o->st == 0) { o->st = __builtin_expect(MR_LINKED, 1) ? mr_resolve(c, o, S, own) : mr_missing(); ++dpl_member_n[o->st > 0 ? MR_N_RUNS : MR_N_UNKNOWN]; }
    const int far = dpl_member_rows_inst; uint32_t bR[0x88 / 4], bC[0x54 / 4], bL[0x74 / 4], bI[0x30 / 4];
    if (o->st < 0 || (!far && !ONE(rec, own == MR_K_266290 ? 0x88u : 0x80u)) || (own == MR_K_266290 && (!X_M32(rec + 0x84u) || (X_M32(rec + 0x84u) != o->proj && MR_MUT != 7)))) { ++dpl_member_n[MR_N_REFUSED]; return 0; }
    mr_entry *const e = o->e; const uint32_t *const R = SRC(bR, rec, own == MR_K_266290 ? 0x88u : 0x80u);
    const uint32_t L = R[0x4C / 4], I = R[0x6C / 4], A = R[0x70 / 4], comp = R[0x58 / 4], v5 = R[0x60 / 4], m2 = e[H_C2].v ? R[0x54 / 4] : 0u, K = own == MR_K_266DD0 ? R[0x78 / 4] : 0u;
    const uint32_t *const G = (const uint32_t *)X_G(0x0031B864u);   /* the last transform, light, instance light, amounts, K */
    const int moved = G[0] != comp, newk = own == MR_K_266DD0 && G[4] != K, lit = L && (G[1] != L || (newk && o->sent != L && MR_MUT != 10)), ilit = I && G[2] != I, amt = G[3] != A;
    if (X_IMG32(0x003F0EC4u) == o->fx || X_IMG32(0x003F0EECu) != R[0x50 / 4] || !MR_REFL_SAME || (lit && !o->light) || (own == MR_K_265ED0 && (X_M32(S + 0xFCu) != R[1] || X_IMG32(0x003F0CFCu) != S)) || (newk && (!L || !K || !ONE(K, 4u))) ||
        (moved && (!comp || (!far && !ONE(comp, 0x54u)))) || (L && (!far && !ONE(L, lit || newk ? 0x74u : 0x10u))) || (I && (!L || (!far && !ONE(I, 0x30u)))) || !v5 || !ONE(v5, 0x10u) || (A && !ONE(A, 8u)) || (m2 && !ONE(m2, 0x40u)) || !xd3d_vsc_rows_open(shadow)) { ++dpl_member_n[MR_N_REFUSED]; return 0; }
    uint32_t t = 0;
#define SET(h, n) (t |= 1u << e[h].id, mr_dst(c, o, e[h].id, (n), shadow))
#define G_SET(i, v) do { if (shadow) o->gw[i] = (v); else X_W32(0x0031B864u + 4u * (i)) = (v); } while (0)
    if (shadow) { o->gw[0] = G[0]; o->gw[1] = G[1]; o->gw[2] = G[2]; o->gw[3] = G[3]; o->gw[4] = G[4]; }
    if (e[H_T20].v) cp4(SET(H_T20, 16u), R + 0x20 / 4);                                      /* 0x26888D */
    if (moved) {
        const float *const C = (const float *)(const void *)SRC(bC, comp, 0x54u); float M[16]; memcpy(M, C, 64);
        G_SET(0, comp);
        if (e[H_WORLD].v) {
            const float s = C[0x50 / 4];
            if (!(s == 0.0f)) for (int i = 0; i < 4; ++i) M[12 + i] = C[0x40 / 4 + i] * (MR_MUT == 1 ? 1.0f : s) + M[12 + i];
            memcpy(SET(H_WORLD, 64u), M, 64);
        }
        if (e[H_WVP].v) {
            const uint32_t v = dpl_offload_view(c, 0x0039FC34u, R[1]) + 0x120u; float V[16], t0[4], t1[4];
            if (ONE(v, 0x40u)) memcpy(V, X_G(v), 64); else x_guest_read(V, v, 64);
            dpl_mm44((float *)(void *)SET(H_WVP, 64u), t0, t1, MR_MUT == 5 ? C : M, V);
        }
        if (e[H_ZERO].v) sp4(SET(H_ZERO, 16u), 0u);
    }
    const uint32_t k1 = X_IMG32(0x002FCB3Cu), k2 = X_IMG32(0x002FCB54u);
    if (L) {                                                                                 /* 0x268B47 */
        const uint32_t *const l = SRC(bL, L, lit ? 0x74u : 0x10u); uint32_t *d;
        if (e[H_LIGHT].v) cp4(SET(H_LIGHT, 16u), l);
        if (lit) {
            G_SET(1, L); if (!shadow) o->sent = L;
            if (e[H_L10].v) { cp4(SET(H_L10, 16u), l + 0x10 / 4); if (e[H_L70].v) sp4(SET(H_L70, 16u), quiet(l[0x70 / 4])); }
            if (e[H_L20].v) cp4(SET(H_L20, 16u), l + 0x20 / 4);
            if (e[H_L30].v) { d = SET(H_L30, 16u); cp4(d, l + 0x30 / 4); d[3] = MR_MUT == 6 ? k2 : k1; }
            if (e[H_L40].v) cp4(SET(H_L40, 16u), l + 0x40 / 4);
            if (e[H_L50].v) { cp4(SET(H_L50, 16u), l + 0x50 / 4); if (e[H_L60].v) cp4(SET(H_L60, 16u), l + 0x60 / 4); }
        }
    }
    if (o->psl && (lit || newk) && !shadow && MR_MUT != 8) {                                 /* the light's pixel constant (L + 40h, w = [2FCB54]): today's call, from the guest's stack as today */
        const uint32_t sp = c->r[4], q = sp - 0x20u; uint32_t v[4]; cp4(v, SRC(bI, L + 0x40u, 0x10u)); v[3] = k2;
        for (uint32_t i = 0; i < 4u; ++i) DPL_SW32(q + 4u * i) = v[i];
        c->r[4] = q; dpl_fx_psc(c, (o->psl & ~0x10000000u) - 1u, q, 0x00264C72u); c->r[4] = sp;
    }
    if (I) {                                                                                 /* 0x268CCD */
        const uint32_t *const p = SRC(bI, I, 0x30u);
        if (ilit) {
            if (MR_MUT != 4) G_SET(2, I);
            if (e[H_IL0].v) cp4(SET(H_IL0, 16u), p);
            if (e[H_IL1].v) { uint32_t *const d = SET(H_IL1, 16u); cp4(d, p + 4); d[3] = k1; }
        }
        if (e[H_IL2].v) {
            const float *const f = (const float *)(const void *)(p + 8); float r; const uint32_t rb = X_IMG32(0x002FCBB0u); memcpy(&r, &rb, 4);
            const float n2 = ((f[0] * f[0] + f[1] * f[1]) + f[2] * f[2]) + f[3] * f[3];
            if (r * r > n2 && MR_MUT != 2) cp4(SET(H_IL2, 16u), SRC(bI, L, 0x10u)); else cp4(SET(H_IL2, 16u), p + 8);
        }
    }
    if (e[H_C5].v) cp4(SET(H_C5, 16u), (const uint32_t *)X_G(v5));                           /* 0x268FA5 */
    if (m2) memcpy(SET(H_C2, 64u), X_G(m2), 64);                                             /* 0x269024 */
    if (amt) {                                                                               /* 0x268DF8 */
        G_SET(3, A);
        if (e[H_A0].v) {
            const uint32_t *const p = A ? (const uint32_t *)X_G(A) : NULL; const uint32_t a = p ? quiet(p[0]) : 0u, b = p && !MR_REFL_OFF ? quiet(p[1]) : 0u;
            sp4(SET(H_A0, 16u), a); if (e[H_A1].v) sp4(SET(H_A1, 16u), b);
        }
    }
    if (e[H_F38].v) sp4(SET(H_F38, 16u), quiet(R[0x38 / 4]));                                /* 0x257B3F's own two */
    if (e[H_F1].v) sp4(SET(H_F1, 16u), k2);
    if (newk) {                                                                              /* 0x269546 */
        if (MR_MUT != 11) G_SET(4, K);
        if (e[H_K].v && MR_MUT != 9) { const uint32_t k0 = X_M32(K); uint32_t *const d = SET(H_K, 16u); d[0] = k0; d[1] = k0; d[2] = 0u; d[3] = 0u; }
    }
    if (MR_MUT == 3) t &= ~(1u << e[H_F38].id);
    for (uint32_t b = t; b; b &= b - 1u) {                                                   /* 0x264EE0: n rows of each value that was set, the words behind it included */
        const int h = __builtin_ctz(b);
        if (shadow) { if (e[h].n > 1u && h != H_WORLD && h != H_WVP && h != H_C2) memcpy(o->sh[h] + 4, e[h].v + 4, (e[h].n - 1u) * 16u); xd3d_vsc_rows_shadow(e[h].slot, o->sh[h], e[h].n); }
        else xd3d_vsc_rows(e[h].slot, e[h].v, e[h].n);
    }
    o->t = t;
    return 1;
#undef SET
#undef G_SET
}
int dpl_member_rows_do(xctx *restrict c, mr_run *o, uint32_t S, uint32_t rec, int own) { const int r = mr_do(c, o, S, rec, own, 0); dpl_member_n[MR_N_TAKEN] += (uint32_t)r; return r; }
/* VERIFY: the same into copies; today's two calls follow, then dpl_member_rows_check */
__attribute__((noinline)) int dpl_member_rows_predict(xctx *restrict c, mr_run *o, uint32_t S, uint32_t rec, int own) { return mr_do(c, o, S, rec, own, 1); }
__attribute__((noinline)) void dpl_member_rows_check(xctx *restrict c, mr_run *o)
{
    DPL_LOCAL_BASES(c);
    const int k = xd3d_vsc_rows_check(); uint32_t bad = k == 0;   /* (-1: the registers were not compared. Not a pass: counted by itself) */
    for (uint32_t i = 0; i < 5u; ++i) bad |= X_M32(0x0031B864u + 4u * i) != o->gw[i];
    for (uint32_t b = o->t; b; b &= b - 1u) {
        const int h = __builtin_ctz(b); const uint32_t n = h == H_WORLD || h == H_WVP || h == H_C2 ? 16u : 4u;
        for (uint32_t i = 0; i < n; ++i) { const uint32_t x = o->e[h].v[i], y = o->sh[h][i]; if (x != y && !((x << 1) > 0xFF000000u && (y << 1) > 0xFF000000u)) bad = 1; }   /* (two NaNs are equal) */
    }
    ++dpl_member_n[k < 0 ? MR_N_NOTCOMP : MR_N_CHECKED]; dpl_member_n[MR_N_DIFFER] += bad;
}
