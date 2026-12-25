/* dpl_proto_files.c - the prototype's videos and music in either of two forms (the user, 12-24), in ux0:data/DPLVita/proto/:
 *   1. the prototype's own disc archives driver4.L<nn>, played at the lists' offsets - as since r321 / r322, and first when they are there;
 *   2. single files videos/NAME.bik, music/NAME.wma (speech/NAME.wma), made by the Windows program DPL Vita Files with files.tsv:
 *      archive offset size file - each is byte for byte the piece of the archive at that offset.
 * The lists (mapping_*.tsv, list_*.tsv, cut_tracks.tsv) name (archive, offset) in both cases, so whoever reads them asks here where that
 * is. Game thread, or the settings screen before the game starts: one at a time, no lock. files.tsv is read once. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dpl_proto_files.h"
#ifndef DPL_PROTO_ROOT
#define DPL_PROTO_ROOT "ux0:data/DPLVita/proto/"
#endif
void xk_os_log(const char *fmt, ...);
#define PLOG(...) xk_os_log("[proto] " __VA_ARGS__)

typedef struct { uint8_t arch; uint32_t off; char file[60]; } one_t;
static one_t *g_f; static int g_n = -1;           /* files.tsv: -1 not read yet */
static signed char g_raw[100];                    /* driver4.L<nn>: 0 not looked at, 1 there, -1 not */

static int arch_no(const char *a) { return a && (a[0] == 'L' || a[0] == 'l') && a[1] >= '0' && a[1] <= '9' && a[2] >= '0' && a[2] <= '9' && !a[3] ? (a[1] - '0') * 10 + a[2] - '0' : -1; }
static int there(const char *p) { FILE *t = fopen(p, "rb"); if (!t) return 0; fclose(t); return 1; }
static int raw_there(int a)
{
    if (!g_raw[a]) { char p[96]; snprintf(p, sizeof p, DPL_PROTO_ROOT "driver4.L%02d", a); g_raw[a] = there(p) ? 1 : -1; }
    return g_raw[a] > 0;
}
static int name_ok(const char *s)                 /* a plain relative name: the file came from the card, not from us */
{
    if (!s[0] || s[0] == '/' || strstr(s, "..") || strlen(s) >= sizeof g_f->file) return 0;
    for (; *s; ++s) if (*s == ':' || *s == '\\' || (unsigned char)*s < 0x20) return 0;
    return 1;
}
static void files_load(void)
{
    g_n = 0;
    FILE *f = fopen(DPL_PROTO_ROOT "files.tsv", "r");
    if (!f) return;                               /* the raw archives, or no prototype at all: the callers' lines say it */
    enum { MAX = 512 };
    one_t *t = malloc(MAX * sizeof *t);
    char line[256]; unsigned bad = 0;
    while (t && g_n < MAX && fgets(line, sizeof line, f)) {
        char *c[4]; int n = 0;
        for (char *p = line, *q; n < 4 && (q = strsep(&p, "\t\r\n")) != NULL; ) c[n++] = q;
        const int a = n == 4 ? arch_no(c[0]) : -1;
        if (a < 0) { if (n > 1 && strcmp(c[0], "archive")) ++bad; continue; }
        if (!name_ok(c[3])) { ++bad; continue; }
        t[g_n].arch = (uint8_t)a; t[g_n].off = (uint32_t)strtoul(c[1], NULL, 0); snprintf(t[g_n].file, sizeof t[g_n].file, "%s", c[3]); ++g_n;
    }
    fclose(f);
    g_f = t;
    PLOG("%s: %d single files (videos, music)\n", DPL_PROTO_ROOT "files.tsv", g_n);
    if (bad) PLOG("[fail] files.tsv: %u lines not understood\n", bad);
}
static const one_t *find(int a, uint32_t off)
{
    if (g_n < 0) files_load();
    for (int i = 0; i < g_n; ++i) if (g_f[i].off == off && g_f[i].arch == a) return &g_f[i];
    return NULL;
}
int dpl_proto_have(const char *arch, uint32_t off)
{
    const int a = arch_no(arch);
    return a >= 0 && (raw_there(a) || find(a, off));
}
int dpl_proto_where(const char *arch, uint32_t off, char *path, unsigned cap, uint32_t *poff)
{
    const int a = arch_no(arch);
    if (a < 0) return 0;
    if (raw_there(a)) { snprintf(path, cap, DPL_PROTO_ROOT "driver4.L%02d", a); *poff = off; return 1; }
    const one_t *o = find(a, off);
    if (!o) return 0;
    snprintf(path, cap, DPL_PROTO_ROOT "%s", o->file);
    if (!there(path)) { PLOG("[fail] %s is in files.tsv but not on the card\n", path); return 0; }
    *poff = 0;
    return 1;
}
