/* dpl_material_box_hle.c - 0x99370 natively: a point against the bounding box of 24 transformed points (material,
 * 2026-10-21; r252p / r265p: 0.76 - 0.89 % of core 0's samples, lifted, plus its 24 D3DXVec4Transform HLE calls a
 * call). The callers are 0x99970 (twice) <- 0x99E50 (a vtable target).
 *
 * stdcall 4, ret 10h: (pts, M, out, pt).
 *   for each of the 24 vec4 at pts (stride 16): r = pts[i] * M through D3DXVec4Transform (0x2A6020, on a local copy,
 *     in place); min / max of r.x, r.y, r.z (start [0x2E99EC] for the minima, [0x2E99E8] for the maxima; comiss, so
 *     a NaN never replaces a bound and never is one).
 *   out = (K, 0, 0, K) with K = [0x2FCB3C]. If minX < pt.x < maxX and minY < pt.y < maxY and minZ < pt.z < maxZ (in
 * (the game's instructions are left out here)
 *
 * This file does that with the transform inline: the HLE's own sums (dpl_d3dx87_hle.c's default mode: each product
 * of two floats in double, summed in its order, rounded once), M read once, no HLE call. It leaves the original's
 * final machine state: registers (eax = 1, or pt with its low byte 0; ecx = out; edx = K's bits), xmm0 - xmm3 as its
 * last loads leave them, the flags of its last comiss, and the dead stack (the frame's last values, the saved
 * registers, the last call's arguments and return address 0x993F1). Its 23 back-edge preemption points are kept,
 * with esp where the original has it there.
 *
 * It runs the ssa.py version instead (src/dpl_material_box_ssa.c, xv_hle_DplBoxTest99370Ssa: the original's code with
 * the HLE calls) when:
 *   - dpl_box99370_native is 0 (exported, default 1; a dpl_menu.c toggle "BOX TEST NATIVE");
 *   - DPL_D3DX selects the HLE's NEON mode (other sums).
 * Domain: pts, M, out and pt do not point into the stack below the entry esp (the frame this function is about to
 * write: no caller can hold a pointer into it). ssa.py's version assumes the same. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

int dpl_box99370_native = 1;   /* 1: the native 0x99370 (this file); 0: the ssa.py version with the HLE calls */
/* THE BOUNDS MEMO (2026-10-26, EXACT; results/box_memo.txt): the 24 transforms and the six bounds depend only on the 24
 * points' 96 dwords, M's 16 and the two start constants - not on the point tested - and the four boxes a tick are the
 * same every tick on the frame fixtures. A call whose 114 input dwords equal a cached entry's (all of them, bit for
 * bit) takes that entry's bounds, x3 and last transformed point instead of computing them; it still makes the loop's
 * 23 preemption points (esp as the loop has it) and everything after the loop as before. Only the context that first
 * ran it, never a dpl_par part. dpl_box99370_memo: 0 off (on the host the 114 compares cost about what the 24
 * transforms do), 1 on (the default: the menu row's default since r333, a 10-27 device keeper; the initializer equals
 * it, so boot needs no k_boot_apply entry), 2 verify (computed and compared with the entry: a "[fail]" line on any
 * difference, through dpl_box_log). Menu row BOX MEMO. Counters: [0] hits, [1] misses, [2] verify differences. */
int dpl_box99370_memo = 1;
uint32_t dpl_box99370_memo_n[3];
enum { BOX_KEY = 96 + 16 + 2, BOX_SLOTS = 16 };
typedef struct { uint32_t valid, key[BOX_KEY], b[6], x3, rb[4]; } box_memo;
static box_memo g_box_memo[BOX_SLOTS];
static const xctx *g_box_owner;
void (*dpl_box_log)(const char *line);   /* the port's logger (as dpl_f4_log): the verify's [fail] line, once a run */

void xv_hle_DplBoxTest99370Ssa(xctx *restrict c);

/* dpl_d3dx87_hle.c's mode: DPL_D3DX unset or 0 is the double-sum mode this file repeats */
static int box_d3dx_default(void)
{
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("DPL_D3DX");
        mode = e ? atoi(e) : 0;
    }
    return mode == 0;
}
static inline uint32_t box_fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float box_ffloat(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

void xv_hle_DplBoxTest99370(xctx *restrict c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t E = c->r[4];                                  /* [E] the return address, [E+4 ..] the arguments */
    const uint32_t A = (E - 12u) & ~15u;                          
    const uint32_t pts = DPL_SM32(E + 4u), pm = DPL_SM32(E + 8u), out = DPL_SM32(E + 0xCu), ppt = DPL_SM32(E + 0x10u);
    if (!dpl_box99370_native || !box_d3dx_default()) {
        xv_hle_DplBoxTest99370Ssa(c);
        return;
    }
    const uint32_t ebx0 = c->r[3], ebp0 = c->r[5], esi0 = c->r[6], edi0 = c->r[7];
    const uint32_t ret = DPL_SM32(E);
     
    DPL_SW32(E - 4u) = ebx0;
    DPL_SW32(A) = ebp0;
    DPL_SW32(A + 4u) = ret;
    DPL_SW32(A - 0x4Cu) = esi0;
    DPL_SW32(A - 0x50u) = edi0;
    const float kmin = X_MF32(0x2E99ECu), kmax = X_MF32(0x2E99E8u);
    float m[16];
    for (int j = 0; j < 16; ++j) m[j] = X_MF32(pm + 4u * (uint32_t)j);   /* the HLE reads all of M before its store */
    float mnx = kmin, mny = kmin, mnz = kmin, mxx = kmax, mxy = kmax, mxz = kmax;
    float x3 = kmin;                                             /* xmm3: minZ as the last point's compare read it */
    uint32_t rb0 = 0, rb1 = 0, rb2 = 0, rb3 = 0;
    /* the bounds memo: the key is every input of the loop below */
    const int memo = dpl_box99370_memo && !c->par && (!g_box_owner || g_box_owner == c);
    uint32_t key[BOX_KEY];
    box_memo *slot = NULL;
    int hit = 0;
    if (memo) {
        g_box_owner = c;
        for (uint32_t i = 0; i < 96u; ++i) key[i] = X_M32(pts + 4u * i);
        for (int j = 0; j < 16; ++j) key[96 + j] = box_fbits(m[j]);
        key[112] = box_fbits(kmin); key[113] = box_fbits(kmax);
        slot = &g_box_memo[((pts >> 4) ^ (pm >> 4) ^ (pm >> 8)) & (BOX_SLOTS - 1u)];   /* (a points array is tested under several matrices) */
        hit = slot->valid && !memcmp(slot->key, key, sizeof key);
    }
    if (hit && dpl_box99370_memo == 1) {
        mnx = box_ffloat(slot->b[0]); mny = box_ffloat(slot->b[1]); mnz = box_ffloat(slot->b[2]);
        mxx = box_ffloat(slot->b[3]); mxy = box_ffloat(slot->b[4]); mxz = box_ffloat(slot->b[5]);
        x3 = box_ffloat(slot->x3);
        rb0 = slot->rb[0]; rb1 = slot->rb[1]; rb2 = slot->rb[2]; rb3 = slot->rb[3];
        for (int i = 0; i < 23; ++i) { c->r[4] = A - 0x50u; X_PREEMPT(); }   /* the loop's 23 back edges */
        ++dpl_box99370_memo_n[0];
        goto bounds;
    }
    uint32_t p = pts;
    for (int outer = 6; outer > 0; --outer) {
        for (int inner = 4; inner > 0; --inner) {
            /* the copy to [ebp-40h..-34h] (four dword moves), then D3DXVec4Transform on it, in place */
            const float v0 = box_ffloat(X_M32(p)), v1 = box_ffloat(X_M32(p + 4u)), v2 = box_ffloat(X_M32(p + 8u)),
                        v3 = box_ffloat(X_M32(p + 0xCu));
            float r[4];
            for (int j = 0; j < 4; ++j) {                        /* dpl_d3dx87_hle.c's default-mode sum, as it is */
                double s = (double)v0 * (double)m[j];
                s = s + (double)v1 * (double)m[4 + j];
                s = s + (double)v2 * (double)m[8 + j];
                s = s + (double)v3 * (double)m[12 + j];
                r[j] = (float)s;
            }
            rb0 = box_fbits(r[0]); rb1 = box_fbits(r[1]); rb2 = box_fbits(r[2]); rb3 = box_fbits(r[3]);
            const float x = r[0], y = r[1], z = r[2];
            if (mnx > x) mnx = x;                                /* comiss [ebp-4], x; jbe skip */
            if (mny > y) mny = y;
            x3 = mnz;
            if (mnz > z) mnz = z;
            if (x > mxx) mxx = x;                                /* comiss x, [ebp-8]; jbe skip */
            if (y > mxy) mxy = y;
            if (z > mxz) mxz = z;
            p += 0x10u;
            if (inner > 1) { c->r[4] = A - 0x50u; X_PREEMPT(); } /* jne 0x993C8 */
        }
        if (outer > 1) { c->r[4] = A - 0x50u; X_PREEMPT(); }      
    }
    if (memo) {
        const uint32_t b[6] = { box_fbits(mnx), box_fbits(mny), box_fbits(mnz), box_fbits(mxx), box_fbits(mxy), box_fbits(mxz) };
        if (hit) {                                               /* verify (2): the entry against what was computed */
            if (memcmp(slot->b, b, sizeof b) || slot->x3 != box_fbits(x3) || slot->rb[0] != rb0 || slot->rb[1] != rb1 ||
                slot->rb[2] != rb2 || slot->rb[3] != rb3) {
                if (!dpl_box99370_memo_n[2]++ && dpl_box_log) dpl_box_log("[fail] [box] the bounds memo: a cached entry differs from the computed bounds");
            }
            ++dpl_box99370_memo_n[0];
        } else {
            ++dpl_box99370_memo_n[1];
        }
        memcpy(slot->key, key, sizeof key);
        memcpy(slot->b, b, sizeof b);
        slot->x3 = box_fbits(x3);
        slot->rb[0] = rb0; slot->rb[1] = rb1; slot->rb[2] = rb2; slot->rb[3] = rb3;
        slot->valid = 1;
    }
bounds:
    /* the frame's last values: the bounds, the counter, the last transformed point, the last call's arguments */
    DPL_SW32(A - 0x04u) = box_fbits(mnx);
    DPL_SW32(A - 0x08u) = box_fbits(mxx);
    DPL_SW32(A - 0x0Cu) = box_fbits(mny);
    DPL_SW32(A - 0x10u) = box_fbits(mxy);
    DPL_SW32(A - 0x14u) = box_fbits(mnz);
    DPL_SW32(A - 0x18u) = box_fbits(mxz);
    DPL_SW32(A - 0x1Cu) = 0u;
    DPL_SW32(A - 0x40u) = rb0; DPL_SW32(A - 0x3Cu) = rb1; DPL_SW32(A - 0x38u) = rb2; DPL_SW32(A - 0x34u) = rb3;
    DPL_SW32(A - 0x54u) = pm;
    DPL_SW32(A - 0x58u) = A - 0x40u;
    DPL_SW32(A - 0x5Cu) = A - 0x40u;
    DPL_SW32(A - 0x60u) = 0x993F1u;
    /* out = (K, 0, 0, K) */
    const float k1 = X_MF32(0x2FCB3Cu);
    const uint32_t kb = box_fbits(k1);
    X_W32(out) = kb;
    X_W32(out + 4u) = 0u;
    X_W32(out + 8u) = 0u;
    X_W32(out + 0xCu) = kb;
    /* the point, read after out is written, each test as the original makes it */
    float x2;
    int inside = 0;
    do {
        x2 = X_MF32(ppt);                      x_comiss(c, x2, mnx);                if (XF_C(c) || XF_Z(c)) break;
        x2 = mxx;                              x_comiss(c, x2, X_MF32(ppt));         if (XF_C(c) || XF_Z(c)) break;
        x2 = X_MF32(ppt + 4u);                 x_comiss(c, x2, mny);                if (XF_C(c) || XF_Z(c)) break;
        x2 = mxy;                              x_comiss(c, x2, X_MF32(ppt + 4u));    if (XF_C(c) || XF_Z(c)) break;
        x2 = X_MF32(ppt + 8u);                 x_comiss(c, x2, mnz);                if (XF_C(c) || XF_Z(c)) break;
        x2 = mxz;                              x_comiss(c, x2, X_MF32(ppt + 8u));    if (XF_C(c) || XF_Z(c)) break;
        inside = 1;
    } while (0);
    if (inside) {                                                /* out = (0, K, 0, K), al = 1 (eax was 0) */
        X_W32(out) = 0u;
        X_W32(out + 4u) = kb;
        X_W32(out + 8u) = 0u;
        X_W32(out + 0xCu) = kb;
        DPL_SW32(A - 0x2Cu) = 0u; DPL_SW32(A - 0x28u) = kb; DPL_SW32(A - 0x24u) = 0u; DPL_SW32(A - 0x20u) = kb;
        c->r[0] = 1u;
    } else {
        DPL_SW32(A - 0x2Cu) = kb; DPL_SW32(A - 0x28u) = 0u; DPL_SW32(A - 0x24u) = 0u; DPL_SW32(A - 0x20u) = kb;
        c->r[0] = ppt & ~0xFFu;                                   
    }
    c->r[1] = out;
    c->r[2] = kb;
    c->r[3] = ebx0; c->r[5] = ebp0; c->r[6] = esi0; c->r[7] = edi0;
    c->xmm[0][0] = k1; c->xmm[0][1] = c->xmm[0][2] = c->xmm[0][3] = 0.0f;
    c->xmm[1][0] = c->xmm[1][1] = c->xmm[1][2] = c->xmm[1][3] = 0.0f;
    c->xmm[2][0] = x2; c->xmm[2][1] = c->xmm[2][2] = c->xmm[2][3] = 0.0f;
    c->xmm[3][0] = x3; c->xmm[3][1] = c->xmm[3][2] = c->xmm[3][3] = 0.0f;
    c->r[4] = E + 0x14u;                                         /* ret 10h */
}
