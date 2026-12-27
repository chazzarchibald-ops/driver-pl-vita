/* port (2026-12-26, research/port_hdswap_1226, the user: "can we try to get model swaping in the game"). Menu row HD MODELS (dpl_hdmodels): TK (1978) and his first car, the
 * Coyote, drawn with models of our own in place of the game's nearest ones. NOT EXACT, default OFF. OFF = one test of one word in xd3d_r_draw and one in exec_draw.
 *
 * HOW. The game keeps running with its own models: its draw is recorded as always (constants, light, fog, state). A draw whose vertex buffer belongs to one of the two model
 * files in memory (their header: version 9 and the file's own number) and whose index range is in our table gets a mark (rdraw_t hd); the render thread then draws our
 * vertices and pictures with the game's own program, constants and state. So the light, the bones, the dents, the car's colour and the fog are the game's. The stencil shadow
 * keeps the game's own shape, and so do the versions the game uses farther away, the glass, the inside and the lamps' glass.
 * A marked draw is never part of a DRAW SERIES / DRAW MERGE: se_cut before it (BA483), gs_invalidate after it (the GPU session).
 * FILE: ux0:data/DPLVita/hd/hdmodels.bin, made by tools/mk_hd.py; not part of the VPK. Read once, by a thread of its own, when the row is first ON in a drive. */
#if HD_PART == 1
int dpl_hdmodels = 0;                /* 0 off, 1 TK and his car, 2 TK only, 3 the car only; initializer = the row's default */
int dpl_hdpaint = 0;                 /* port (12-27) HD CAR PAINTWORK: 0 the finer pictures, 1 the first ones (a mesh's alt word); initializer = the row's default */
#define HD_PATH "ux0:data/DPLVita/hd/hdmodels.bin"
#define HD_MAGIC 0x31444844u         /* DHD1 */
typedef struct { uint32_t off, bytes, w, h, mips, block, clamp, pad; } hd_tex_t;
typedef struct { uint32_t off_v, off_i, nv, ni, natt; int32_t t0, t2; uint32_t alt; int32_t reg[8]; } hd_mesh_t;   /* vertices: natt runs of nv float4, in reg[]'s order; alt: 1 + another picture for t0, for t2 << 8; 0 = none */
typedef struct { uint32_t uid, start, count, first, n, pad[3]; } hd_map_t;
#define HD_MAXTEX 32u
#define HD_MAXMAP 48u
static struct {
    int state;                       /* atomic: 0 not asked for, 1 being read, 2 there, -1 no file / not usable */
    uint32_t n_tex, n_mesh, n_map, off_t, off_m;
    hd_tex_t *tex; hd_mesh_t *mesh; hd_map_t *map;   /* one block (malloc), never freed */
    uint8_t *gt, *gm;                /* the pictures and the meshes in memory the GPU reads */
} g_hd;
static unsigned g_hd_n[4];           /* since the 5 s line: draws marked, meshes drawn, triangles, draws GXM refused */
int dpl_hd_state(void) { return __atomic_load_n(&g_hd.state, __ATOMIC_ACQUIRE); }   /* the menu's hint */
static int hd_load(void)
{
    const SceUID fd = sceIoOpen(HD_PATH, SCE_O_RDONLY, 0);
    if (fd < 0) { RLOG("[fail] HD MODELS: no %s (0x%08X): the game's own models stay\n", HD_PATH, (unsigned)fd); return -1; }
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    const uint32_t size = (uint32_t)sceIoLseek32(fd, 0, SCE_SEEK_END);
    sceIoLseek32(fd, 0, SCE_SEEK_SET);
    const char *why = NULL;
    void *mem = NULL; SceUID blk = -1; uint8_t *f = NULL;
    if (size < 4096u || size > (24u << 20)) why = "its size";
    else {
        blk = sceKernelAllocMemBlock("dpl_hd_read", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, (size + 0xFFFu) & ~0xFFFu, NULL);
        if (blk < 0 || sceKernelGetMemBlockBase(blk, &mem) < 0) why = "no memory to read it";
        else {
            f = (uint8_t *)mem;
            for (uint32_t o = 0; o < size && !why; ) { const uint32_t k = size - o < (256u << 10) ? size - o : 256u << 10; const int r = sceIoRead(fd, f + o, k); if (r <= 0) why = "a read error"; else o += (uint32_t)r; }
        }
    }
    sceIoClose(fd);
    uint32_t h[16] = { 0 };
    if (!why) {
        memcpy(h, f, sizeof h);
        uint32_t x = 0; const uint32_t *w = (const uint32_t *)(const void *)(f + 64);
        for (uint32_t i = 0, n = (size - 64u) / 4u; i < n; ++i) x ^= w[i] * (2u * i + 1u);
        if (h[0] != HD_MAGIC || h[1] != 1u) why = "not this version's file";
        else if (h[2] != size || h[3] != x || (size & 3u)) why = "damaged (size or checksum): copy it again";
        else if (!h[4] || h[4] > HD_MAXTEX || !h[5] || h[5] > 256u || !h[6] || h[6] > HD_MAXMAP || h[7] > size || 64u + h[4] * 32u + h[5] * 64u + h[6] * 32u > h[7]) why = "its table";
    }
    if (!why) {
        const uint32_t tb = h[4] * (uint32_t)sizeof(hd_tex_t) + h[5] * (uint32_t)sizeof(hd_mesh_t) + h[6] * (uint32_t)sizeof(hd_map_t);
        uint8_t *t = (uint8_t *)malloc(tb);
        if (!t) why = "no memory for its table";
        else {
            memcpy(t, f + 64, tb);
            g_hd.n_tex = h[4]; g_hd.n_mesh = h[5]; g_hd.n_map = h[6];
            g_hd.tex = (hd_tex_t *)(void *)t; g_hd.mesh = (hd_mesh_t *)(void *)(t + h[4] * sizeof(hd_tex_t)); g_hd.map = (hd_map_t *)(void *)((uint8_t *)g_hd.mesh + h[5] * sizeof(hd_mesh_t));
            uint32_t te = h[7], ms = size;
            for (unsigned i = 0; i < h[4]; ++i) {
                const hd_tex_t *q = &g_hd.tex[i];
                if ((q->block != 8u && q->block != 16u) || q->w < 4u || q->h < 4u || q->w > 2048u || q->h > 2048u || (q->w & (q->w - 1u)) || (q->h & (q->h - 1u)) || !q->mips || q->mips > 10u
                    || q->off < h[7] || q->off > size || q->bytes > size - q->off || xv_bc_chain_bytes(q->w, q->h, q->mips, q->block) != q->bytes) { why = "a picture's entry"; break; }
                if (q->off + q->bytes > te) te = q->off + q->bytes;
            }
            for (unsigned i = 0; i < h[5] && !why; ++i) {
                const hd_mesh_t *q = &g_hd.mesh[i];
                const uint32_t vb = q->nv * q->natt * 16u, ib = q->ni * 2u;
                if (!q->nv || q->nv > 65535u || !q->natt || q->natt > 8u || !q->ni || q->ni > 200000u || q->ni % 3u || q->off_v < te || q->off_v > size || vb > size - q->off_v || q->off_i < te || q->off_i > size || ib > size - q->off_i
                    || q->t0 < 0 || q->t0 >= (int32_t)h[4] || q->t2 < -1 || q->t2 >= (int32_t)h[4]
                    || (q->alt & 0xFFu) > h[4] || q->alt >> 8 > h[4]) { why = "a mesh's entry"; break; }
                for (unsigned a = 0; a < q->natt; ++a) if (q->reg[a] < 0 || q->reg[a] > 15) why = "a mesh's inputs";
                const uint16_t *ix = (const uint16_t *)(const void *)(f + q->off_i);
                for (uint32_t k = 0; k < q->ni; ++k) if (ix[k] >= q->nv) { why = "a mesh's indices"; break; }
                if (q->off_v < ms) ms = q->off_v;
                if (q->off_i < ms) ms = q->off_i;
            }
            for (unsigned i = 0; i < h[6] && !why; ++i) if (!g_hd.map[i].n || g_hd.map[i].first >= h[5] || g_hd.map[i].n > h[5] - g_hd.map[i].first) why = "a draw's entry";
            if (!why) {
                g_hd.off_t = h[7]; g_hd.off_m = ms;
                const uint32_t bt = te - h[7], bm = size - ms;
                const int cd = vglMemFree(VGL_MEM_VRAM) > (size_t)(bt + bm) + (24u << 20);   /* the graphics memory keeps 24 MB for the game's own */
                g_hd.gt = (uint8_t *)vgl_alloc_locked(bt, cd ? VGL_MEM_VRAM : VGL_MEM_RAM); g_hd.gm = (uint8_t *)vgl_alloc_locked(bm, cd ? VGL_MEM_VRAM : VGL_MEM_RAM);
                if (!g_hd.gt || !g_hd.gm) why = "no graphics memory for it";
                else {
                    memcpy(g_hd.gm, f + ms, bm);
                    for (unsigned i = 0; i < h[4] && !why; ++i) {
                        const hd_tex_t *q = &g_hd.tex[i];
                        uint32_t o = 0, lw = q->w, lh = q->h;
                        for (uint32_t l = 0; l < q->mips; ++l, lw = lw > 1u ? lw >> 1 : 1u, lh = lh > 1u ? lh >> 1 : 1u) {
                            if (xv_bc_reorder_range(g_hd.gt + (q->off - h[7]) + o, f + q->off + o, lw, lh, q->block, 0, ((lw + 3u) / 4u) * ((lh + 3u) / 4u)) < 0) { why = "a picture's size"; break; }
                            o += xv_bc_level_bytes(lw, lh, q->block);
                        }
                    }
                    __sync_synchronize();
                    if (!why) RLOG("HD MODELS: %s read in %u ms: %u pictures (%u KB), %u meshes (%u KB) in %s memory, %u draws\n", HD_PATH, (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000u),
                                   h[4], bt >> 10, h[5], bm >> 10, cd ? "graphics" : "main", h[6]);
                }
            }
        }
    }
    if (blk >= 0) sceKernelFreeMemBlock(blk);
    if (why) { RLOG("[fail] HD MODELS: %s: %s: the game's own models stay\n", HD_PATH, why); return -1; }
    return 2;
}
static int hd_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    __atomic_store_n(&g_hd.state, hd_load(), __ATOMIC_RELEASE);
    return sceKernelExitDeleteThread(0);
}
static __attribute__((noinline)) void hd_start(void)
{
    int none = 0;
    if (!__atomic_compare_exchange_n(&g_hd.state, &none, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    extern int dpl_cores_create(const char *, SceKernelThreadEntry, int, int, int) __attribute__((weak));   /* dpl_cores.c */
    const SceUID t = dpl_cores_create ? dpl_cores_create("dpl_hd", hd_thread, 0x10000100 + 20, 64 * 1024, 2 /* DPL_ROLE_HELPER */)
                                      : sceKernelCreateThread("dpl_hd", hd_thread, 0x10000100 + 20, 64 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (t < 0 || sceKernelStartThread(t, 0, NULL) < 0) { RLOG("[fail] HD MODELS: no thread to read the file (0x%08X)\n", (unsigned)t); __atomic_store_n(&g_hd.state, -1, __ATOMIC_RELEASE); }
}
/* the row is ON: 0 = the game's draw as it is, else 1 + our table's entry for it. The recording thread */
static __attribute__((noinline)) int hd_see(uint32_t vs_va, int indexed, uint32_t prim, uint32_t count, uint32_t data)
{
    const int car = vs_va == 0x00318C60u;
    if ((!car && vs_va != 0x00317FD8u) || !indexed || prim != 6u || xd3d_state.up_draw || dpl_hdmodels == (car ? 2 : 3)) return 0;
    if (!(g_setup_rt && g_rthread && g_defer_tex && g_defer_inputs && g_gxd)) return 0;   /* the program is chosen on the render thread, from our pictures' formats */
    const int st = __atomic_load_n(&g_hd.state, __ATOMIC_ACQUIRE);
    if (st != 2) { if (!st) hd_start(); return 0; }
    const uint32_t vb = xd3d_state.stream_vb[0], head = car ? 0xA000u : 0x4000u;         /* the vertices' place in the two files */
    if (!vb) return 0;
    const uint32_t pos = X_M32(vb + 4u) & 0x03FFFFFFu;
    if (pos < head || (pos & 3u)) return 0;
    const uint32_t f = 0x80000000u | (pos - head);
    if (X_M32(f) != 9u) return 0;
    const uint32_t uid = X_M32(f + 4u), start = ((data & 0x03FFFFFFu) - (pos - head) - X_M32(f + 56u)) / 2u;
    for (unsigned i = 0; i < g_hd.n_map; ++i) if (g_hd.map[i].count == count && g_hd.map[i].start == start && g_hd.map[i].uid == uid) { g_hd_n[0]++; return (int)i + 1; }
    return 0;
}

#elif HD_PART == 2
static GLuint g_hd_name[HD_MAXTEX];                       /* the render thread's */
static void hd_tex(rtex_t *o, int t)
{
    const hd_tex_t *q = &g_hd.tex[t];
    const uint32_t h = o->rq_h ? o->rq_h : 1u;
    if (!g_hd_name[t]) glGenTextures(1, &g_hd_name[t]);
    memset(o, 0, sizeof *o);
    o->kind = 1; o->init = 3; o->mipf = 2; o->target = GL_TEXTURE_2D; o->name = g_hd_name[t];
    o->gf = q->block == 16u ? SCE_GXM_TEXTURE_FORMAT_UBC3_ABGR : SCE_GXM_TEXTURE_FORMAT_UBC1_ABGR;
    o->w = q->w; o->h = q->h; o->mips = q->mips; o->data = g_hd.gt + (q->off - g_hd.off_t);
    o->ua = o->va = q->clamp ? SCE_GXM_TEXTURE_ADDR_CLAMP : SCE_GXM_TEXTURE_ADDR_REPEAT;
    o->mag = o->min = SCE_GXM_TEXTURE_FILTER_LINEAR;
    o->rq_h = h; o->rq_format = q->block == 16u ? 0x0F00u : 0x0C00u;      /* setup_on_rt: a compressed picture, not turned (rq 0: bind_texture leaves it) */
}
static void hd_texs(rdraw_t *d, const hd_mesh_t *k)
{
    const uint32_t alt = dpl_hdpaint ? k->alt : 0u;           /* a file from before 12-27 has 0 there */
    hd_tex(&d->tex[0], alt & 0xFFu ? (int)(alt & 0xFFu) - 1 : k->t0);
    if (k->t2 >= 0) hd_tex(&d->tex[2], alt >> 8 ? (int)(alt >> 8) - 1 : k->t2);
}
static void hd_draw(rdraw_t *d, const float *vc, uint8_t *pl)
{
    const hd_map_t *m = &g_hd.map[d->hd - 1u];
    rattr_t in[16];
    const unsigned nin = d->nattr < 16u ? d->nattr : 16u;
    memcpy(in, d->attr, nin * sizeof in[0]);
    d->mode = GL_TRIANGLES; d->dkind = 1; d->lidx = 0;
    for (unsigned i = 0; i < m->n; ++i) {
        const hd_mesh_t *k = &g_hd.mesh[m->first + i];
        if (i) hd_texs(d, k);
        for (unsigned t = 0; t < 4u; ++t) exec_tex(t, &d->tex[t]);
        glActiveTexture(GL_TEXTURE0);
        state_apply(&d->st);
        unsigned na = 0;
        for (unsigned a = 0; a < nin; ++a) {
            unsigned r = 0;
            while (r < k->natt && k->reg[r] != in[a].r) ++r;
            if (r == k->natt && in[a].kind != 1) continue;               /* the game's own vertices: not for our indices (the input reads 0 0 0 1) */
            d->attr[na] = in[a];
            if (r < k->natt) { d->attr[na].kind = 2; d->attr[na].ptr = g_hd.gm + (k->off_v - g_hd.off_m) + (size_t)r * k->nv * 16u; d->attr[na].offset = 0; }
            ++na;
        }
        d->nattr = (uint8_t)na; d->n = (GLsizei)k->ni; d->idx = g_hd.gm + (k->off_i - g_hd.off_m);
        if (gxd_draw(d, vc, pl)) { g_hd_n[1]++; g_hd_n[2] += k->ni / 3u; } else g_hd_n[3]++;
    }
    gs_invalidate();
}
#endif
#undef HD_PART
