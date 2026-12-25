/* dpl_postpos.h - the draw-pass offload's position bisect, for timed copies (tools/timed_copy.py --post-call /
 * --entry-post): dpl_offload_post_at(c, K) posts the deferred region and waits for it when dpl_offload_post_pos == K
 * (src/dpl_frame_hle.c, which has the list of positions); otherwise nothing. */
#pragma once
#include "xv_x86rt.h"

void dpl_offload_post_at(xctx *c, int k);
