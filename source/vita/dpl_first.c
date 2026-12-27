/* dpl_first.c - a first start on a new Vita (port, 12-26; the user: "can we have the game automatically create the data files to be placed in
 * the proto folder so they dont have to download them separately"). Before the game's files are looked for, so a start without them makes the
 * folders they go into. The lists only name places in the prototype's own files; without those files the port does not use them. */
#include <stdio.h>
#include <string.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include "dpl_log.h"
#include "dpl_first.h"
#include "gxm/xgl_seen.h"

#define FIRST_ROOT "ux0:data/DPLVita"

/* whole or not at all: <name>.tmp, synced, then renamed */
static int put(const char *path, const void *p, unsigned n)
{
    char tmp[128];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    const SceUID fd = sceIoOpen(tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return fd;
    int w = sceIoWrite(fd, p, n);
    if (w == (int)n) { const int s = sceIoSyncByFd(fd, 0); if (s < 0) w = s; }
    const int c = sceIoClose(fd);
    if (w != (int)n || c < 0) { sceIoRemove(tmp); return w < 0 ? w : c < 0 ? c : -1; }
    sceIoRemove(path);                             /* only ever a file of 0 bytes (below); sceIoRename does not replace */
    const int r = sceIoRename(tmp, path);
    if (r < 0) sceIoRemove(tmp);
    return r < 0 ? r : 0;
}

void dpl_first_files(void)
{
    SceIoStat st;
    int made = 0, wrote = 0, other = 0, bad = 0;
    static const char *const dir[] = { FIRST_ROOT "/game", FIRST_ROOT "/proto" };
    for (unsigned i = 0; i < 2; ++i) {
        if (sceIoGetstat(dir[i], &st) >= 0) continue;
        const int r = sceIoMkdir(dir[i], 0777);
        if (r < 0) { ++bad; dpl_logf("[first] [fail] folder %s: 0x%08X\n", dir[i], (unsigned)r); }
        else ++made;
    }
    for (unsigned i = 0; i < DPL_FIRST_LISTS; ++i) {
        const dpl_first_list *l = &dpl_first_lists[i];
        char path[112];
        snprintf(path, sizeof path, "%s/%s", dir[1], l->name);
        if (sceIoGetstat(path, &st) >= 0 && st.st_size > 0) { other += st.st_size != (SceOff)l->size; continue; }   /* a player's own stays */
        const int r = put(path, l->data, l->size);
        if (r < 0) { ++bad; dpl_logf("[first] [fail] %s: 0x%08X\n", path, (unsigned)r); }
        else ++wrote;
    }
    if (made || wrote || other || bad)
        dpl_logf("[first] folders made %d, lists written %d of %d into %s, %d of another size kept, %d failed\n", made, wrote, (int)DPL_FIRST_LISTS, dir[1], other, bad);
}

void dpl_first_seeds(void)
{
    unsigned was = 0, now = 0;
    xgl_seen_stats(&was, NULL, NULL);
    for (unsigned i = 0; i < dpl_first_nkeys; ++i) xgl_seen_add(dpl_first_keys[i]);
    xgl_seen_stats(&now, NULL, NULL);
    if (now != was) dpl_logf("[first] shader programs known: %u, now %u (%u come with the port)\n", was, now, dpl_first_nkeys);
}
