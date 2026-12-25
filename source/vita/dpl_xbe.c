/* dpl_xbe.c - the game's program from the player's own default.xbe (Port, 2026-12-22, ADD96 BA373).
 *
 * The VPK holds no file of the game: the player copies the game's files to ux0:data/DPLVita/game, and the program's data is laid
 * out from the default.xbe there at every start, as the console's loader does (and tools' xbe_image.py did for dpl_image.bin,
 * which our VPK used to carry): the headers at the base, each section's bytes at its address, zero between and after them.
 * The port is made for exactly one version of that file, so its size and SHA-256 are checked, not only its header.
 * dpl_image.bin is still taken when the XBE is not usable (our own test installs).
 * No system calls in here: the reads come through a function pointer, so the PC test runs this same code. */
#include <string.h>
#include "dpl_xbe.h"

static const uint8_t k_sha[32] = {   /* default.xbe, Driver: Parallel Lines (USA, Europe) */
    0x1e,0xb2,0xe9,0xc8,0xd6,0xd3,0x9e,0x2c,0xe7,0x49,0xf5,0x60,0x12,0x3b,0xae,0x30,
    0xe8,0x18,0x75,0x6a,0xac,0x0b,0x6a,0xbd,0xbd,0x9e,0x63,0xe3,0x41,0x00,0x96,0x6e };

static const uint32_t k_k[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
    0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
    0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
    0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha_block(uint32_t h[8], const uint8_t *p)
{
    uint32_t w[64], s[8];
    for (int i = 0; i < 16; ++i) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; ++i)
        w[i] = w[i - 16] + (ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3)) + w[i - 7]
             + (ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10));
    memcpy(s, h, sizeof s);
    for (int i = 0; i < 64; ++i) {
        const uint32_t a = s[0], e = s[4];
        const uint32_t t1 = s[7] + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & s[5]) ^ (~e & s[6])) + k_k[i] + w[i];
        const uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & s[1]) ^ (a & s[2]) ^ (s[1] & s[2]));
        s[7] = s[6]; s[6] = s[5]; s[5] = e; s[4] = s[3] + t1; s[3] = s[2]; s[2] = s[1]; s[1] = a; s[0] = t1 + t2;
    }
    for (int i = 0; i < 8; ++i) h[i] += s[i];
}
void dpl_sha256(const void *data, uint32_t n, uint8_t out[32])
{
    uint32_t h[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 };
    const uint8_t *p = data; uint8_t b[128];
    uint32_t left = n;
    for (; left >= 64; left -= 64, p += 64) sha_block(h, p);
    memset(b, 0, sizeof b); memcpy(b, p, left); b[left] = 0x80;
    const uint32_t end = left < 56 ? 64 : 128;
    const uint64_t bits = (uint64_t)n * 8;
    for (int i = 0; i < 8; ++i) b[end - 1 - (uint32_t)i] = (uint8_t)(bits >> (8 * i));
    for (uint32_t o = 0; o < end; o += 64) sha_block(h, b + o);
    for (int i = 0; i < 32; ++i) out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
}

static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

int dpl_xbe_check(const uint8_t *f, uint32_t n)
{
    uint8_t h[32];
    if (n < 0x178 || memcmp(f, "XBEH", 4)) return DPL_XBE_NOT_XBE;
    if (n != DPL_XBE_FILE) return DPL_XBE_SIZE;
    dpl_sha256(f, n, h);
    return memcmp(h, k_sha, sizeof h) ? DPL_XBE_VERSION : DPL_XBE_OK;
}

/* f: a file dpl_xbe_check took; img: DPL_XBE_IMAGE bytes. The bounds are checked all the same */
int dpl_xbe_unpack(const uint8_t *f, uint8_t *img)
{
    const uint32_t head = u32(f + 0x108), ns = u32(f + 0x11C), so = u32(f + 0x120) - DPL_XBE_BASE;
    if (u32(f + 0x104) != DPL_XBE_BASE || u32(f + 0x10C) != DPL_XBE_IMAGE || head > DPL_XBE_FILE || head > DPL_XBE_IMAGE) return DPL_XBE_LAYOUT;
    if (ns > 64 || so > DPL_XBE_FILE || ns * 0x38 > DPL_XBE_FILE - so) return DPL_XBE_LAYOUT;
    memset(img, 0, DPL_XBE_IMAGE);
    memcpy(img, f, head);
    for (uint32_t i = 0; i < ns; ++i) {
        const uint8_t *s = f + so + i * 0x38;
        const uint32_t at = u32(s + 4) - DPL_XBE_BASE, raw = u32(s + 12), len = u32(s + 16);
        if (at > DPL_XBE_IMAGE || len > DPL_XBE_IMAGE - at || raw > DPL_XBE_FILE || len > DPL_XBE_FILE - raw) return DPL_XBE_LAYOUT;
        memcpy(img + at, f + raw, len);
    }
    return DPL_XBE_OK;
}

/* tmp: DPL_XBE_FILE + 1 bytes for the file, zero again on return. DPL_XBE_OK: img holds the program (r->from says whose) */
int dpl_xbe_load(dpl_xbe_read rd, const char *xbe, const char *const *image, int nimage, uint8_t *tmp, uint8_t *img, dpl_xbe_res *r)
{
    r->from = -1;
    r->bytes = rd(xbe, tmp, 0, DPL_XBE_FILE + 1);
    r->xbe = r->bytes < 0 ? DPL_XBE_MISSING : dpl_xbe_check(tmp, (uint32_t)r->bytes);
    if (r->xbe == DPL_XBE_OK) r->xbe = dpl_xbe_unpack(tmp, img);
    if (r->bytes > 0) memset(tmp, 0, (uint32_t)r->bytes);
    if (r->xbe == DPL_XBE_OK) { r->from = 0; return DPL_XBE_OK; }
    for (int i = 0; i < nimage; ++i) {
        uint8_t h[8];
        if (rd(image[i], h, 0, 8) != 8 || u32(h) != DPL_XBE_BASE || u32(h + 4) != DPL_XBE_IMAGE) continue;
        if (rd(image[i], img, 8, DPL_XBE_IMAGE) != (int)DPL_XBE_IMAGE) continue;
        r->from = i + 1;
        return DPL_XBE_OK;
    }
    return r->xbe;
}

const char *dpl_xbe_why(int v)
{
    static const char *const w[] = { "ok", "not found", "another size", "not an Xbox program", "same size, other contents", "unexpected layout" };
    return v >= 0 && v < (int)(sizeof w / sizeof w[0]) ? w[v] : "?";
}
