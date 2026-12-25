/* xv_fm_movs.h - E4 (coordinator 12-16, ADD96 BA164 / BA166): a rep movs whose byte count the compiler knows, copied in place
 * over the CALLER's guest-memory macros (X_G / X_GW as they stand where x_str_movs is used: the generated library's prelude
 * locals, dpl_guest.h's DPL_GUEST_LOCALS bases), instead of a call to the helper x_str_movs that looks the pages up again and
 * calls memmove. Included by xv_x86rt.h's XV_GEN_FASTMEM section (the generated library) and at the end of dpl_guest.h
 * (typed handlers with local bases, not the worker / part-mark / mode-copy builds, which keep their own helpers).
 * The fast path: REP, DF clear, a constant count of 1 .. 4096 bytes, both runs inside their 4 KB page, the guest runs apart;
 * then one memcpy (or, if two guest-distinct runs share a host page, the forward element copy rep movs makes), and esi / edi /
 * ecx as the helper leaves them. Every other call is the function itself, (x_str_movs)(...).
 * Switch: int xv_fm_movs_on (xv_x86rt.c; the menu's FAST COPIES, default 0). Off, a constant-count site pays one load and a branch.
 * Harness builds (XH_HARNESS + XV_CHECK_GUEST_ADDRESS): the fast path for ANY count when xh_e4_on (xh.c: XH_E4=0 none, 1 the
 * candidate run only, 2 both), the run handed to the read observers and the destination span taken as the helper does, and
 * xh_e4_fast counting the copies made here. */
#pragma once
static inline __attribute__((always_inline)) void xv_fm_movs_fwd_(uint8_t *q, const uint8_t *p, uint32_t n, unsigned sz)
{
    if (sz == 4u) for (uint32_t i = 0; i < n; i += 4u) { uint32_t v; memcpy(&v, p + i, 4); memcpy(q + i, &v, 4); }
    else if (sz == 2u) for (uint32_t i = 0; i < n; i += 2u) { uint16_t v; memcpy(&v, p + i, 2); memcpy(q + i, &v, 2); }
    else for (uint32_t i = 0; i < n; ++i) q[i] = p[i];
}
#if defined(XH_HARNESS) && defined(XV_CHECK_GUEST_ADDRESS)
extern unsigned long xh_e4_fast; extern int xh_e4_on;
#define XV_FM_MOVS_K_(n_) xh_e4_on
#define XV_FM_MOVS_PTRS_(s_, d_, n_, p_, q_) do { if (xh_rd_on && xh_rd_fn) for (uint32_t k_ = 4u; k_ < (n_); k_ += 4u) xh_rd_fn((s_) + k_); \
    (p_) = (const uint8_t *)X_G(s_); (q_) = (uint8_t *)X_GWN((d_), (n_)); ++xh_e4_fast; } while (0)
#elif defined(XV_FM_MOVS_AUDIT)   /* a compile-only audit (never linked): a site whose count gcc knows calls the first, else the second */
int xv_fm_movs_known_(void); int xv_fm_movs_unknown_(void);
#define XV_FM_MOVS_K_(n_) (__builtin_constant_p(n_) ? xv_fm_movs_known_() : xv_fm_movs_unknown_())
#define XV_FM_MOVS_PTRS_(s_, d_, n_, p_, q_) do { (p_) = (const uint8_t *)X_G(s_); (q_) = (uint8_t *)X_GW(d_); } while (0)
#else
extern int xv_fm_movs_on;   /* xv_x86rt.c: the menu's FAST COPIES (initializer 0 = the row's default); read only where the count is constant */
#define XV_FM_MOVS_K_(n_) (__builtin_constant_p(n_) && xv_fm_movs_on)
#define XV_FM_MOVS_PTRS_(s_, d_, n_, p_, q_) do { (p_) = (const uint8_t *)X_G(s_); (q_) = (uint8_t *)X_GW(d_); } while (0)
#endif
#undef x_str_movs
#define x_str_movs(c_, sz_, mode_) do { \
    xctx *const xv_mc_ = (c_); const unsigned xv_msz_ = (sz_); const int xv_mm_ = (mode_); \
    const uint32_t xv_mn_ = xv_mc_->r[1] * xv_msz_, xv_ms_ = xv_mc_->r[6], xv_md_ = xv_mc_->r[7]; \
    if (XV_FM_MOVS_K_(xv_mn_) && xv_mm_ == X_STR_REP && xv_mn_ - 1u < 4096u && !xv_mc_->df \
        && (xv_ms_ & 0xFFFu) <= 4096u - xv_mn_ && (xv_md_ & 0xFFFu) <= 4096u - xv_mn_ \
        && (uint32_t)(xv_md_ - xv_ms_) >= xv_mn_ && (uint32_t)(xv_ms_ - xv_md_) >= xv_mn_) { \
        const uint8_t *xv_mp_; uint8_t *xv_mq_; \
        XV_FM_MOVS_PTRS_(xv_ms_, xv_md_, xv_mn_, xv_mp_, xv_mq_); \
        if ((uintptr_t)xv_mq_ - (uintptr_t)xv_mp_ >= xv_mn_ && (uintptr_t)xv_mp_ - (uintptr_t)xv_mq_ >= xv_mn_) memcpy(xv_mq_, xv_mp_, xv_mn_); \
        else xv_fm_movs_fwd_(xv_mq_, xv_mp_, xv_mn_, xv_msz_); \
        xv_mc_->r[6] = xv_ms_ + xv_mn_; xv_mc_->r[7] = xv_md_ + xv_mn_; xv_mc_->r[1] = 0u; \
    } else (x_str_movs)(xv_mc_, xv_msz_, xv_mm_); \
} while (0)
