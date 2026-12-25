/* dpl_xbe.h - the game's program from the player's own default.xbe (Port, 2026-12-22, ADD96 BA373). See dpl_xbe.c. */
#pragma once
#include <stdint.h>
#define DPL_XBE_FILE   3293184u    /* the file's size */
#define DPL_XBE_BASE   0x00010000u /* where the image starts in guest memory */
#define DPL_XBE_IMAGE  4153568u    /* the image's size there (the header's SizeOfImage) */
enum { DPL_XBE_OK = 0, DPL_XBE_MISSING, DPL_XBE_SIZE, DPL_XBE_NOT_XBE, DPL_XBE_VERSION, DPL_XBE_LAYOUT };
/* reads up to max bytes of path from off; the bytes read, < 0: cannot be opened / read */
typedef int (*dpl_xbe_read)(const char *path, void *to, uint32_t off, uint32_t max);
typedef struct { int xbe; int bytes; int from; } dpl_xbe_res;   /* the XBE's verdict and size read; from: 0 the XBE, 1.. the image file used, -1 nothing */
void dpl_sha256(const void *data, uint32_t n, uint8_t out[32]);
int dpl_xbe_check(const uint8_t *f, uint32_t n);
int dpl_xbe_unpack(const uint8_t *f, uint8_t *img);
int dpl_xbe_load(dpl_xbe_read rd, const char *xbe, const char *const *image, int nimage, uint8_t *tmp, uint8_t *img, dpl_xbe_res *r);
const char *dpl_xbe_why(int verdict);
