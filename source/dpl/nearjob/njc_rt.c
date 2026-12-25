/* njc_rt.c (M4, BA416): the near-car job's own runtime: its page table, its indirect calls, the way out when a call has no copy. One job at a time. */
#include <stdint.h>
#include <string.h>
#include <setjmp.h>
#include "xv_x86rt.h"
const uint32_t *njc_xpt;                          /* the job's page table */
typedef struct { xv_fn_t from, to; uint32_t eip; } njc_pair_t;
extern const njc_pair_t njc_pairs[]; extern const unsigned njc_npairs;
extern const xv_fn_entry_t xv_hle_table[]; extern const unsigned xv_hle_table_count;
extern const xv_fn_entry_t *xv_hle_extra __attribute__((weak));
static struct { uint32_t t; xv_fn_t fn; } nc_[512];
jmp_buf njc_out; volatile uint32_t njc_out_at, njc_out_from;   /* the address without a copy; 0 = none */
volatile int njc_stop;                            /* core 0 has given the job up: it leaves at its next call or loop check (njc_out_at 2) */
__attribute__((noreturn, noinline)) void njc_bail(uint32_t at, uint32_t from) { njc_out_at = at; njc_out_from = from; longjmp(njc_out, 1); }
static __attribute__((noinline)) xv_fn_t nc_find(xctx *c, uint32_t t)
{
    xv_fn_t f = xv_lookup(t);
    if (!f) for (unsigned i = 0; i < xv_hle_table_count; ++i) if (xv_hle_table[i].eip == t && xv_hle_table[i].fn) { f = xv_hle_table[i].fn; break; }
    if (!f && &xv_hle_extra && xv_hle_extra) for (unsigned i = 0; xv_hle_extra[i].eip; ++i) if (xv_hle_extra[i].eip == t) { f = xv_hle_extra[i].fn; break; }
    if (f) for (unsigned i = 0; i < njc_npairs; ++i) if (njc_pairs[i].from == f) { const unsigned s = (t >> 2) & 511u; nc_[s].fn = njc_pairs[i].to; nc_[s].t = t; return njc_pairs[i].to; }
    njc_bail(t, c->r[4]);
}
void njc_call(xctx *c, uint32_t t) { if (njc_stop) njc_bail(2u, t); const unsigned s = (t >> 2) & 511u; (nc_[s].t == t && nc_[s].fn ? nc_[s].fn : nc_find(c, t))(c); }
void njc_preempt(xctx *c) { if (njc_stop) njc_bail(2u, 0u); c->preempt = 0x7FFFFFFF; }          /* (the job gives no time away; its loops are the game's own, and the join watches the clock) */
void njc_trap(xctx *c, uint32_t at) { (void)c; njc_bail(at ? at : 1u, 0u); }
int njc_ls0(xctx *c) { (void)c; return 0; }                     /* (dpl_vehpar_lightsample is the vehicle loop's recorder: not ours) */
int njc_cache0(xctx *c, void (*row)(xctx *)) { (void)c; (void)row; return 0; }   /* (the job's light cells are its own pages: no lock) */
/* runs the slot's copy on the job's context: 1 done, 0 a call had no copy (njc_out_at) */
void njc_xv_hle_DplT0022AF40Timed(xctx *c);
int njc_run(xctx *c, const uint32_t *table)
{
    njc_xpt = table; c->xpt = table; c->preempt = 0x7FFFFFFF; njc_out_at = 0;
    if (setjmp(njc_out)) return 0;
    njc_xv_hle_DplT0022AF40Timed(c);
    return 1;
}
