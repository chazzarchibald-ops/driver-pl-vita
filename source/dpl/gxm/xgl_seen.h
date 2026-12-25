/* xgl_seen.h - COMPILE SHADERS (R457): the GPU layer's SEEN LIST (GPU backend, 2026-11-22; research/gpu_seen_1122).
 * The render's program keys (prog_key_t, dpl_render_vgl.c: 32 bytes, opaque here) as the game first makes each program,
 * kept in ux0:data/shader_cache/<title>/seen1.bin, so the boot screen's COMPILE SHADERS can compile every program the user's
 * runs have used - from the keys, through the current eboot's translator - before the game starts.
 * seen1.bin: a 16-byte header { u32 magic 'DSN1', u32 format 1, u32 the render's PROG_KEY_VERSION, u32 0 } then 36-byte
 * records { the 32-byte key, u32 FNV-1a of the key's 32 bytes }, appended. A torn tail / a bad record is dropped at load (and
 * the file rewritten clean); a different key version: the file is renamed seen1.v<old>.bin and the list starts empty.
 * Game-derived data: stays on the Vita. */
#ifndef XGL_SEEN_H
#define XGL_SEEN_H
#include <stdint.h>

#define XGL_SEEN_KEY 32u                 /* the record's key size: sizeof(prog_key_t) */

/* Once at every boot, right after dpl_render_init (vglInitExtended made the cache directory): loads seen1.bin into the
 * dedupe set and starts the writer thread (core 3, low priority). key_version = the render's PROG_KEY_VERSION. Returns the
 * number of keys (a second call returns it again), < 0 when it can't (no cache directory yet, no memory). */
int xgl_seen_load(uint32_t key_version);

/* The render, each NEW non-debug key (program_for): copied into the list when not there yet; the writer thread appends
 * it to seen1.bin. Any thread; no file I/O on the caller's. Before xgl_seen_load: dropped (one [fail] line). */
void xgl_seen_add(const void *key32);

/* The boot screen's COMPILE SHADERS, before the game starts (any thread; one at a time: one compiler). For each key:
 * texts(key, &vertex, &fragment) gives the two sources (malloc'd; freed here; < 0: the key no longer resolves); a source
 * whose program is in the eboot's pack or in the cache is skipped, the rest compiled into the cache (.tmp + rename: no
 * partial entry). cancel(u) is asked before each shader; progress(done, total, compiled, u) after each key (on the
 * calling thread). Returns the number compiled (also when cancelled), < 0 when the list was never loaded. One log line at
 * the end: keys, shaders already there, compiled, failed, keys not resolvable, cancelled at. */
int xgl_seen_compile(int (*texts)(const void *key32, char **vtext, char **ftext),
                     void (*progress)(int done, int total, int compiled, void *u), int (*cancel)(void *u), void *u);

/* the counts so far (the 5 s line / the boot screen): keys in the list, keys on file, keys dropped (list full) */
void xgl_seen_stats(unsigned *keys, unsigned *on_file, unsigned *dropped);

/* the last xgl_seen_compile's result, for the boot screen ("compiled N, failed F, not compilable at boot U"): shaders
 * already in the pack or the cache, shaders compiled, shaders that failed to compile (each counted once a run), keys whose
 * texts did not resolve. All 0 before the first run. Any pointer may be NULL. */
void xgl_seen_last(unsigned *have, unsigned *compiled, unsigned *failed, unsigned *unresolvable);
#endif
