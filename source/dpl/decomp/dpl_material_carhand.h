#ifndef DPL_MATERIAL_CARHAND_H
#define DPL_MATERIAL_CARHAND_H
/* ---- guest addresses through one calculation a pointer (ch22) ----
 * Every object of the game's heap has an address from 80000000h up; there the guest maps straight (80000000h.. and F0000000h.., 64 MB each) onto the RAM. An address below that (a stack, the image) takes the page of its base:
 * its pages follow each other (ch_h_low). The image's own data goes through the image base. */
extern uint8_t *ch_h_low(uint32_t u) __attribute__((const));
static inline __attribute__((always_inline)) uint8_t *ch_h(uint8_t *xram, uint32_t u) { return __builtin_expect((int32_t)u < 0, 1) ? xram + (u & 0x3FFFFFFu) : ch_h_low(u); }
/* a pointer into this thread's stack in nearly every call (the root checks that the 64 KB around esp are one piece) */
static inline __attribute__((always_inline)) uint8_t *ch_hs(uint8_t *xram, uint32_t stkb, uint32_t e, uint32_t u)
{
    return __builtin_expect(((u ^ e) >> 16) == 0u, 1) ? xram + (uint32_t)(stkb + u) : ch_h(xram, u);
}
/* a virtual call: the new copy where the group has one, else the game's way (ch_vcall.c); each site remembers its last target (only the game thread runs these copies) */
typedef void (*ch_fn)(xctx *); typedef struct { uint32_t t; ch_fn f; } ch_site;
ch_fn ch_vfind(uint32_t t);
#ifndef xv_call
void xv_call(xctx *c, uint32_t target);
#endif
#if defined(XH_HARNESS)   /* a target a test stands in for goes through xv_call, as the translated code's call does */
int xh_icall_direct(uint32_t target);
#define CH_RA(a, r) (DPL_SW32(a) = (r))   /* the return address on the guest stack: the harness's stand-ins look it up; nothing in the port does */
#define ch_vcall(c, tg) do { const uint32_t t_ = (tg); const ch_fn f_ = xh_icall_direct(t_) ? ch_vfind(t_) : 0; if (f_) f_(c); else xv_call(c, t_); } while (0)
#else
#define CH_RA(a, r) ((void)0)
#define ch_vcall(c, tg) do { static ch_site k_; const uint32_t t_ = (tg); if (__builtin_expect(k_.t != t_, 0)) { k_.f = ch_vfind(t_); k_.t = t_; } if (k_.f) k_.f(c); else xv_call(c, t_); } while (0)
#endif
#if defined(XV_CHECK_GUEST_ADDRESS) || defined(XV_STAMP_WRITES) || defined(XV_COW_CHECK)   /* builds that watch every access: the ordinary macros */
#define CH8(u, k)     X_M8((u) + (uint32_t)(k))
#define CH16(u, k)    X_M16((u) + (uint32_t)(k))
#define CH32(u, k)    X_M32((u) + (uint32_t)(k))
#define CHF32(u, k)   X_MF32((u) + (uint32_t)(k))
#define CHW8(u, k)    X_W8((u) + (uint32_t)(k))
#define CHW16(u, k)   X_W16((u) + (uint32_t)(k))
#define CHW32(u, k)   X_W32((u) + (uint32_t)(k))
#define CHWF32(u, k)  X_WF32((u) + (uint32_t)(k))
#define CI8(a)    X_M8(a)
#define CI16(a)   X_M16(a)
#define CI32(a)   X_M32(a)
#define CIF32(a)  X_MF32(a)
#define CIW8(a)   X_W8(a)
#define CIW16(a)  X_W16(a)
#define CIW32(a)  X_W32(a)
#define CIWF32(a) X_WF32(a)
#define CHS8 CH8
#define CHS16 CH16
#define CHS32 CH32
#define CHSF32 CHF32
#define CHSW8 CHW8
#define CHSW16 CHW16
#define CHSW32 CHW32
#define CHSWF32 CHWF32
#else
#define CH8(u, k)     (*(uint8_t *)(ch_h(xram_, (u)) + (k)))
#define CH16(u, k)    (*(xu16_u *)(ch_h(xram_, (u)) + (k)))
#define CH32(u, k)    (*(xu32_u *)(ch_h(xram_, (u)) + (k)))
#define CHF32(u, k)   (*(xf32_u *)(ch_h(xram_, (u)) + (k)))
#define CHS8(u, k)    (*(uint8_t *)(ch_hs(xram_, stkb_, e, (u)) + (k)))
#define CHS16(u, k)   (*(xu16_u *)(ch_hs(xram_, stkb_, e, (u)) + (k)))
#define CHS32(u, k)   (*(xu32_u *)(ch_hs(xram_, stkb_, e, (u)) + (k)))
#define CHSF32(u, k)  (*(xf32_u *)(ch_hs(xram_, stkb_, e, (u)) + (k)))
#define CI8(a)   (*(uint8_t *)(imgb_ + (a)))
#define CI16(a)  (*(xu16_u *)(imgb_ + (a)))
#define CI32(a)  (*(xu32_u *)(imgb_ + (a)))
#define CIF32(a) (*(xf32_u *)(imgb_ + (a)))
#define CHW8 CH8
#define CHW16 CH16
#define CHW32 CH32
#define CHWF32 CHF32
#define CHSW8 CHS8
#define CHSW16 CHS16
#define CHSW32 CHS32
#define CHSWF32 CHSF32
#define CIW8 CI8
#define CIW16 CI16
#define CIW32 CI32
#define CIWF32 CIF32
#endif
#endif
