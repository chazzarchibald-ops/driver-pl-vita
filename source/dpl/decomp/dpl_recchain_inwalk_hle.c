/* INPUT WALK NATIVE (Recchain, 2026-12-11): 0x1DD8F0, the walk over one input map's actions, with its whole callee chain
 * (0x1DD550 button / 0x1DD370 one binding -> the manager's 0x9F280 / 0x9F390 -> the pad's 0x1D3B80 / 0x1D3BD0) as one
 * native function. Exact: outputs, the manager's port cell, registers, x87 slots and status word, the dead stack.
 *
 * SWITCH dpl_inwalk, default 1 (= the menu default). No row: the callers ask at each walk,
 *     if (!(dpl_inwalk && dpl_inwalk_run(c))) f_001DD8F0(c);
 * so OFF, and a walk this file refuses, are the call as it was. Callers: the tick's slot 3 (dpl_frame_hle.c), the camera
 * (dpl_lod_camupd_hle.c and its timed copy dpl_lod_camupdc_hle.c), the game clock's fire (dpl_tickguard_hle.c, through
 * dpl_inwalk_clock below). 0xE60E9 (rare) keeps the lift.
 *
 * Two passes. Pass 1 computes every action's value and writes the outputs; it writes no stack. It notes the last button action
 * with a pad read behind one of its bindings (FULL: it overwrites every dead word the earlier actions left, except the axis' own
 * words, which are noted). Pass 2 runs again from that action on, writing the stack words the lift leaves. The walk reads nothing
 * it writes (but the port cell in the aggregate mode, which no binding reads there), so pass 2 sees pass 1's values.
 * The preempt check comes first: another guest fiber may run there, so every input is read after it, and nothing yields
 * until the walk is done (Material's review). EFLAGS on return are not the lift's: no caller reads them. */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"
#if defined(XH_HARNESS)
#define DPL_IW_OWN(addr, fn) do { uint32_t xvfn_ = xv_cur_fn; xv_cur_fn = 0x80000000u | (uint32_t)(addr); fn(c); xv_cur_fn = xvfn_; } while (0)
#else
#define DPL_IW_OWN(addr, fn) XV_HLE_CALL(addr, fn)
#endif
#if defined(XH_HARNESS)
uint32_t dpl_inwalk_n[3];                                       /* harness only: walks done, walks refused, clock steps */
#define IW_N(i) (++dpl_inwalk_n[i])
#else
#define IW_N(i) ((void)0)
#endif
#define LIKELY(x) __builtin_expect(!!(x), 1)
#define AI static inline __attribute__((always_inline))
AI uint32_t iw_u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
AI float iw_f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
/* fld m32: the conversion itself (a signalling NaN goes quiet, the FPU's flush mode applies); kept by an empty asm */
AI double iw_q(double d)
{
#if defined(__x86_64__) || defined(__i386__)
    __asm__("" : "+x"(d));
#elif defined(__arm__) || defined(__aarch64__)
    __asm__("" : "+w"(d));
#endif
    return d;
}
typedef struct {
    uint32_t mgr, port, agg, e;       /* e: esp at entry */
    float z;                          /* [0x2FCB38] */
    double s1, s2, s3; uint32_t x23, cc;  /* the x87 slots under the entry top; s2 / s3 only in the aggregate mode */
    uint32_t full;                    /* the action read a pad (pass 1) */
} iw_t;
#define SK(off, v) do { if (stk) DPL_SW32(w->e - (off)) = (v); } while (0)

/* one manager call. sb: the callee's frame bias (button 0x68, axis 0x48): [e - sb] = its saved ebp. The argument cell is e - sb + 0xC. */
AI float iw_mgr(xctx *c, iw_t *w, uint32_t b, const uint32_t ebp, const uint32_t ebx, const uint32_t esi, const uint32_t edi,
                const uint32_t sb, const uint32_t ret20, const uint32_t ret28, const int agg, const int stk, DPL_BASES_PARAMS)
{
    (void)c; DPL_BASES_USED();
    const uint32_t id = b & 0xFFFFu, a20 = (b >> 16) & 0xFFu;
    SK(sb - 0xCu, id); SK(sb - 8u, 0u); SK(sb - 4u, a20 ? ret20 : ret28); SK(sb, ebp);
    SK(sb + 4u, a20 ? esi : edi);
    const uint32_t tab = a20 ? 0x375720u : 0x37576Cu;
    if (agg) {
        w->full = 1; w->x23 = 1;
        if (a20) { SK(sb + 8u, ebx); SK(sb + 0xCu, edi); } else { SK(sb + 8u, ebx); SK(sb + 0xCu, esi); }
        SK(sb + 0x10u, id); SK(sb + 0x18u, a20 ? 0x9F29Eu : 0x9F3AEu); SK(sb + 0x1Cu, w->e - sb);
        for (uint32_t k = 0; k < 4u; ++k) {
            const double v = iw_q((double)X_MF32((k * 90u + id) * 4u + tab));
            SK(sb + 0x14u, k);
            w->s1 = v; w->s3 = v;
            w->cc = v > (double)w->z ? 0u : v == (double)w->z ? 0x4000u : v < (double)w->z ? 0x100u : 0x4500u;
            if (a20 ? v > (double)w->z : !(v == (double)w->z)) {
                if (!a20 || id != 0x12u) X_W32(w->mgr + 8u) = k;
                w->s2 = (double)w->z;
                return (float)v;
            }
        }
        w->s2 = (double)w->z; w->s1 = (double)w->z;
        return (float)iw_q((double)w->z);
    }
    if (a20) {
        uint32_t u;
        if (__builtin_expect(id == 0x3039u, 0)) u = X_M8(w->mgr + 0x14u) ? 0u : X_M32(w->mgr + 0x10u);
        else if (__builtin_expect(id == 8u, 0)) u = X_M8(w->mgr + 0x1Cu) ? 0u : X_M32(w->mgr + 0x18u);
        else {
            const float v = (float)iw_q((double)X_MF32((w->port * 90u + id) * 4u + 0x375720u));
            w->full = 1;
            SK(sb + 8u, id); SK(sb + 0xCu, w->port); SK(sb + 0x10u, 0x9F32Eu); SK(sb + 0x14u, w->e - sb);
            SK(sb - 0xCu, iw_u(v));
            w->s1 = (double)v;
            return v;
        }
        SK(sb - 0xCu, u);
        w->s1 = iw_q((double)iw_f(u));
        return (float)w->s1;
    }
    w->full = 1;
    SK(sb + 8u, id); SK(sb + 0xCu, w->port); SK(sb + 0x10u, 0x9F3EFu); SK(sb + 0x14u, w->e - sb);
    const double v = iw_q((double)X_MF32((w->port * 90u + id) * 4u + 0x37576Cu));
    w->s1 = v;
    return (float)v;
}

/* 0x1DD370: one binding's value (an axis half). esi / edi: the walk's */
AI float iw_half(xctx *c, iw_t *w, uint32_t b, uint32_t ret, uint32_t wbx, uint32_t esi, uint32_t edi, float *x1, uint32_t *hx1,
                 const int agg, const int stk, DPL_BASES_PARAMS)
{
    SK(0x30u, ret); SK(0x34u, w->e - 4u); SK(0x38u, wbx);
    float v = iw_mgr(c, w, b, w->e - 0x34u, b >> 16, esi, edi, 0x48u, 0x1DD390u, 0x1DD3D5u, agg, stk, DPL_BASES);
    if ((b >> 16) & 0xFFu) { if (b >> 24) v = v == w->z ? 1.0f : 0.0f; }
    else {
        *x1 = v; *hx1 = 1;
        if (b >> 24) v = v > 0.0f ? v : 0.0f;
        else v = 0.0f > v ? 0.0f - v : 0.0f;
    }
    SK(0x2Cu, iw_u(v));
    w->s1 = iw_q((double)v);
    return v;
}

typedef struct { uint32_t act, esi, edi, ax_p, ax_f, ax; } iw_mark;
/* the actions from `i` on; returns the last value. out: write the outputs (pass 1) */
AI float iw_run(xctx *c, iw_t *w, const uint32_t self, const uint32_t unused, uint32_t i, const uint32_t n, uint32_t esi, uint32_t edi,
                float *px1, uint32_t *phx1, iw_mark *m, const int agg, const int stk, DPL_BASES_PARAMS)
{
    const uint32_t ebx = self + 0xCu, e = w->e;
    float x0 = 0.0f, x1 = *px1; uint32_t hx1 = *phx1;
    uint32_t ap = 0, af = 0, ax = 0;
    const uint32_t one = X_M32(0x2FCB3Cu);
    for (; i < n; ++i, edi += 12u) {
        if (X_M8(esi)) {                                            /* an axis: two bindings */
            const uint32_t p = esi + 4u, b1 = X_M32(esi + 4u), b2 = X_M32(esi + 8u);
            esi += 12u;
            SK(0x10u, p); SK(8u, esi);
            SK(0x2Cu, b2);
            const float a = iw_half(c, w, b2, 0x1DD944u, ebx, esi, edi, &x1, &hx1, agg, stk, DPL_BASES);
            const float b = iw_half(c, w, b1, 0x1DD952u, ebx, esi, edi, &x1, &hx1, agg, stk, DPL_BASES);
            const double d = iw_q((double)a) - iw_q((double)b);
            w->s1 = d; x0 = (float)d;
            SK(0x14u, iw_u(x0));
            ap = p; af = iw_u(x0); ax = 1;
        } else {                                                    /* a button: the min over its bindings */
            const uint32_t cnt = X_M8(esi + 1u), at = esi;
            uint32_t acc = one;
            w->full = 0;
            SK(0x18u, one); SK(0x30u, unused); SK(0x34u, 0x1DD97Cu); SK(0x38u, e - 4u);
            SK(0x44u, e - 0x1Cu); SK(0x50u, esi);
            esi += 4u;
            if (cnt) { SK(0x54u, ebx); SK(0x58u, edi); }
            for (uint32_t k = cnt; k; --k) {
                const uint32_t b = X_M32(esi); esi += 4u;
                SK(0x4Cu, b);
                const float r = iw_mgr(c, w, b, e - 0x38u, b >> 16, e - 8u, k, 0x68u, 0x1DD59Bu, 0x1DD5CAu, agg, stk, DPL_BASES);
                float v = r;
                SK(0x3Cu, iw_u(r));
                if ((b >> 16) & 0xFFu) { if (b >> 24) v = r == w->z ? 1.0f : 0.0f; }
                else if (b >> 24) v = r > w->z ? r : 0.0f;
                else v = 0.0f > r ? 0.0f - r : 0.0f;
                SK(0x40u, iw_u(v));
                x1 = iw_f(acc); hx1 = 1;
                if (x1 > v) acc = iw_u(v);   /* the smallest: every binding of a chord has to be down */
            }
            SK(8u, esi); SK(0x2Cu, acc); SK(0x1Cu, acc);
            x0 = iw_f(acc);
            if (!stk && w->full) { m->act = i; m->esi = at; m->edi = edi; m->ax_p = ap; m->ax_f = af; m->ax = ax; }
        }
        if (!stk) {
            const uint32_t fl = X_M8(edi + 4u);
            X_WF32(edi) = x0;
            if (fl) { x1 = 0.0f; hx1 = 1; if (x0 == 0.0f) X_W8(edi + 4u) = 0; }
        }
    }
    *px1 = x1; *phx1 = hx1;
    return x0;
}

#if defined(XH_HARNESS)
int dpl_inwalk = 0;                                             /* the menu's INPUT WALK NATIVE; read once a walk by the callers */
#else
int dpl_inwalk = 1;   /* the Vita: = the menu row's default 1 (12-14); the PC tests keep theirs and set it themselves */
#endif

/* 1: the walk is done, ecx's caller sees what 0x1DD8F0 leaves. 0: nothing was done; the caller runs 0x1DD8F0 */
int dpl_inwalk_run(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t self = c->r[1];
    const uint32_t n0 = X_M32(self + 0xC0Cu);
    if (n0 - 1u >= 256u) { IW_N(1); return 0; }                              /* no actions, or no real map */
    c->preempt -= (int)n0 - 1; X_PREEMPT();                     /* the lift: one check an action; everything below is read after it */
    const uint32_t mgr = X_M32(0x339988u), n = X_M32(self + 0xC0Cu);
    const uint32_t vt = X_M32(mgr), dvt = X_M32(X_M32(mgr + 4u));
    if (!LIKELY(X_M32(vt + 0x20u) == 0x9F280u && X_M32(vt + 0x28u) == 0x9F390u && X_M32(dvt + 0x20u) == 0x1D3B80u &&
                X_M32(dvt + 0x28u) == 0x1D3BD0u && n - 1u < 256u)) { IW_N(1); return 0; }
    iw_t w; memset(&w, 0, sizeof w);
    w.mgr = mgr; w.port = X_M32(mgr + 8u); w.agg = X_M8(mgr + 0xCu); w.e = c->r[4]; w.z = X_MF32(0x2FCB38u);
    w.s1 = c->st[(c->fsp - 1u) & 7u];                        /* no binding at all: the slot stays */
    const uint32_t e = w.e, esi0 = X_M32(self + 4u) + 4u, unused = X_M32(self + 8u), ebx = self + 0xCu;
    DPL_SW32(e - 4u) = c->r[5]; DPL_SW32(e - 0x20u) = c->r[3]; DPL_SW32(e - 0x24u) = c->r[6]; DPL_SW32(e - 0x28u) = c->r[7];
    DPL_SW32(e - 0xCu) = self;
    iw_mark m = { 0, esi0, ebx, 0, 0, 0 };
    float x1 = 0.0f, x0, y1 = 0.0f; uint32_t hx1 = 0, hy1 = 0;
    if (w.agg) {
        x0 = iw_run(c, &w, self, unused, 0, n, esi0, ebx, &x1, &hx1, &m, 1, 0, DPL_BASES);
    } else x0 = iw_run(c, &w, self, unused, 0, n, esi0, ebx, &x1, &hx1, &m, 0, 0, DPL_BASES);
    if (m.ax) { DPL_SW32(e - 0x10u) = m.ax_p; DPL_SW32(e - 0x14u) = m.ax_f; DPL_SW32(e - 0x48u) = e - 0x34u; }
    iw_mark m2;
    if (w.agg) iw_run(c, &w, self, unused, m.act, n, m.esi, m.edi, &y1, &hy1, &m2, 1, 1, DPL_BASES);
    else iw_run(c, &w, self, unused, m.act, n, m.esi, m.edi, &y1, &hy1, &m2, 0, 1, DPL_BASES);
    const uint32_t f = c->fsp;
    c->st[(f - 1u) & 7u] = w.s1;
    if (w.x23) {                                             /* the aggregate mode's fcomi: condition codes and TOP */
        c->fsw = (uint16_t)((c->fsw & ~0x4700u) | w.cc | (((f - 3u) & 7u) << 11));
        c->st[(f - 2u) & 7u] = w.s2; c->st[(f - 3u) & 7u] = w.s3; }
    c->xmm[0][0] = x0; c->xmm[0][1] = c->xmm[0][2] = c->xmm[0][3] = 0.0f;
    if (hx1) { c->xmm[1][0] = x1; c->xmm[1][1] = c->xmm[1][2] = c->xmm[1][3] = 0.0f; }
    IW_N(0);
    c->r[0] = n; c->r[1] = n * 3u; c->r[2] = ebx + n * 12u; c->r[4] = e + 4u;
    return 1;
}

/* 0xFB410, the game clock's step of the top machine, with the walk inside (dpl_tickguard_hle.c's DplClockFire calls it when the
 * switch is on and its target is 0xFB410). thiscall ecx = the machine's owner, no arguments. */
void xv_call(xctx *c, uint32_t target);
void xv_hle_DplStateStep(xctx *c);
void dpl_inwalk_clock(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    IW_N(2);
    X_PUSH32(c->r[6]); c->r[6] = c->r[1];
    c->r[1] = X_M32(0x339988u); c->r[0] = X_M32(c->r[1]);
    { const uint32_t t = X_M32(c->r[0] + 0xCu); X_PUSH32(0xFB41Eu); xv_call(c, t); }          /* the pad poll */
    c->r[1] = X_M32(0x339C00u); X_PUSH32(0xFB429u); xv_call(c, 0xFBF40u);
    c->r[1] = X_M32(0x339AE0u) + 4u; X_PUSH32(0xFB437u);
    if (!dpl_inwalk_run(c)) xv_call(c, 0x1DD8F0u);
    c->r[1] = X_M32(0x33992Cu); c->r[2] = X_M32(c->r[1]);
    { const uint32_t t = X_M32(c->r[2] + 0x10u); X_PUSH32(0xFB442u); xv_call(c, t); }
    for (;;) {
        c->r[1] = X_M32(0x33992Cu); c->r[0] = X_M32(c->r[1]);
        { const uint32_t t = X_M32(c->r[0] + 0x14u); X_PUSH32(0xFB44Du); xv_call(c, t); }
        X_W8(c->r[6] + 0xC0u) = (uint8_t)c->r[0];
        if (!(uint8_t)c->r[0]) break;
        c->r[1] = c->r[6] + 8u; X_PUSH32(0xFB45Fu); DPL_IW_OWN(0x1DBE80u, xv_hle_DplStateStep);
        if (!(uint8_t)c->r[0]) break;
        X_PREEMPT();
    }
    const uint8_t al = X_M8(c->r[6] + 0xC0u);
    c->r[0] = (c->r[0] & ~0xFFu) | al;
    X_FLAGS(XK_LOGIC, 0, 0, al, 8);
    if (al) {                                                   /* jmp 0x1DB2F0: the state's update, which returns to our caller */
        c->r[1] = c->r[6] + 8u; c->r[6] = X_POP32();
        c->r[1] = X_M32(c->r[1]); c->r[0] = X_M32(c->r[1]);
        xv_call(c, X_M32(c->r[0] + 0xCu));
        return;
    }
    c->r[6] = X_POP32(); c->r[4] += 4u;
}
