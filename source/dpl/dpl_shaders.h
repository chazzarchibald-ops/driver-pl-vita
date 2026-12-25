/* dpl_shaders.h - the Cg sources of DPL's shaders (dpl_shaders_gen.c, tools/gen_dpl_shaders.py). */
#ifndef DPL_SHADERS_H
#define DPL_SHADERS_H
#include <stdint.h>

typedef struct {
    uint32_t fnv;          /* FNV-1a of the vertex program blob (xd3d_dpl.inc's shader object +12) */
    uint32_t va;           /* where the blob is in the XBE */
    int c_base, c_count;   /* uniform float4 c[c_count]: c[i] is D3D constant c_base + i */
    uint32_t inputs;       /* bit N: reads v-register N (attribute "xinN") */
    const char *src;       /* //@BGRA@ marks where D3DCOLOR inputs get swizzled */
} dpl_vs_source;

typedef struct {
    uint32_t va;           /* X_D3DPIXELSHADERDEF in the XBE */
    uint32_t hash;         /* FNV-1a of its 240 bytes */
    uint32_t textures;     /* bit N: samples texN */
    const char *src;
} dpl_ps_source;

extern const dpl_vs_source dpl_vs_sources[];
extern const unsigned dpl_vs_source_count;
extern const dpl_ps_source dpl_ps_sources[];
extern const unsigned dpl_ps_source_count;

#endif
