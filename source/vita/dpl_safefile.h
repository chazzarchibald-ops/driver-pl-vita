/* dpl_safefile.h - the port's settings files written whole or not at all (ideas_1129 SAFE SAVE, rev 2, Port, 11-30).
 *
 * Before: options_save (dpl/dpl_menu.c) opened options.txt with SCE_O_TRUNC and ignored sceIoWrite's return, and SPECIAL
 * CONFIGURATIONS (vita/dpl_settings.c write_file) did the same with fopen / fwrite for env.txt, options.txt and the shader
 * stamp: a crash, a freeze + Power Off or a full card in the middle of a save left a cut or empty file, and the next boot
 * ran the defaults for every row after the cut ("[fail] options: reading ... returned 0: defaults this boot").
 *
 * dpl_safe_write: <name>.tmp is written, its write, sync and close checked; then <name> becomes <name>.bak (the old .bak
 * removed first, so sceIoRename never has to replace a file, as vita/dpl_main.c's dpl.log keeping does) and <name>.tmp
 * becomes <name>. Any failure: one [fail] line, and <name> keeps its old bytes (or, stopped between the two renames, the
 * complete <name>.tmp is there for the readers). A 0-byte save is a save like any other: SPECIAL CONFIGURATIONS writes an
 * empty env.txt when every env row is back at its default (their default removes the key's line).
 * dpl_safe_read, for EVERY reader of these files (the menu's options_load, SPECIAL CONFIGURATIONS' read_file, env.txt and
 * ARENA IN 1 MB BLOCKS in vita/dpl_main.c, PMU COUNTERS in dpl/dpl_pmu.c), so the boot's readers and the menu agree:
 *   <name> read (any size, 0 bytes too):  <name>. Rev 2 (skeptic F1): an EMPTY <name> is never replaced by its .bak - an
 *                                          all-default env.txt is empty, and rev 1 brought the old settings back from the .bak;
 *   <name> there, its read failed:         a [fail] line with the sce error; <name>.bak when it has bytes, else 0 bytes;
 *   <name> missing:                        <name>.tmp when there (a "[safe save]" line), else no file (the defaults).
 * A missing <name> never falls back to the .bak: deleting options.txt still means the defaults (the user's reset, the
 * Port's boot-default runs; a reset by FTP deletes <name>.tmp with <name>). Old eboots read <name> only.
 * The .tmp (rev 2, skeptic F8: rev 1 said only a save stopped between its renames leaves one): a save cut WHILE writing it
 * leaves a partial .tmp too. It is read only when <name> is missing as well (the first save on a card, or the first save
 * after a reset by deletion, cut in its few ms): its rows, the defaults after the cut - what a cut save gave before SAFE
 * SAVE, in that one state only. A trailer check was declined: it changes options.txt's bytes (the sheets' sha reads) or
 * costs two more card operations at every menu close (REV2.txt F8).
 * Every failed step is a [fail] line (feedback-surface-silent-failures). Nothing here runs per frame: a menu close, SPECIAL
 * CONFIGURATIONS, the boot's reads. */
#ifndef DPL_SAFEFILE_H
#define DPL_SAFEFILE_H
#include <stdio.h>
#include <string.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include "dpl_log.h"

enum { DPL_SAFE_PATH = 160 };   /* the settings paths are < 48 characters (ux0:data/DPLVita/...) */
#define DPL_SAFE_NOENT ((int)0x80010002)   /* SCE_ERROR_ERRNO_ENOENT: sceIoOpen's "no such file" */

/* The file's bytes into buf (at most cap - 1, then a 0): > 0 bytes read, 0 a file but no bytes (empty; or unreadable with no
 * .bak that has bytes), -1 no file (the defaults). which (may be NULL): where the bytes came from, 0 <name>, 1 <name>.tmp,
 * 2 <name>.bak, -1 none. err (may be NULL; rev 2, skeptic F9): <name>'s sce error (an open error other than "no such file",
 * or a read error), else 0 - options_load prints it in its [fail] line as before SAFE SAVE. */
static inline int dpl_safe_read(const char *path, char *buf, unsigned cap, int *which, int *err)
{
    char alt[DPL_SAFE_PATH];
    int n = -1, w = -1;
    if (which) *which = -1;
    if (err) *err = 0;
    if (!cap) return -1;
    buf[0] = 0;
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd >= 0) {
        n = sceIoRead(fd, buf, cap - 1);
        sceIoClose(fd);
        if (n >= 0) w = 0;                             /* rev 2 (F1): 0 bytes are <name>'s too: never its .bak */
        else {
            if (err) *err = n;
            dpl_logf("[fail] safe save: reading %s returned 0x%08X\n", path, (unsigned)n);
            if (snprintf(alt, sizeof alt, "%s.bak", path) < (int)sizeof alt && (fd = sceIoOpen(alt, SCE_O_RDONLY, 0)) >= 0) {
                const int b = sceIoRead(fd, buf, cap - 1);
                sceIoClose(fd);
                if (b > 0) {
                    dpl_logf("[safe save] %s unreadable: read %s, %d bytes (the save before the last)\n", path, alt, b);
                    n = b; w = 2;
                } else if (b < 0) dpl_logf("[fail] safe save: reading %s returned 0x%08X\n", alt, (unsigned)b);
            }
            if (n < 0) n = 0;                          /* a file, unreadable, no .bak with bytes: the caller's [fail] line */
        }
    } else {
        if (fd != DPL_SAFE_NOENT) {                    /* rev 2 (F9): any other open error is said; then read as missing */
            if (err) *err = fd;
            dpl_logf("[fail] safe save: opening %s returned 0x%08X: read as a missing file\n", path, (unsigned)fd);
        }
        if (snprintf(alt, sizeof alt, "%s.tmp", path) < (int)sizeof alt && (fd = sceIoOpen(alt, SCE_O_RDONLY, 0)) >= 0) {
            n = sceIoRead(fd, buf, cap - 1);
            sceIoClose(fd);
            if (n < 0) { dpl_logf("[fail] safe save: reading %s returned 0x%08X\n", alt, (unsigned)n); n = 0; }
            if (n > 0) w = 1;
            dpl_logf("[safe save] %s missing: read %s, %d bytes (a save stopped before its last rename)\n", path, alt, n);
        }
    }
    buf[n > 0 ? n : 0] = 0;
    if (which) *which = w;
    return n;
}
/* 1: <name> holds the len bytes. 0: a [fail] line; <name> keeps its old bytes (or, stopped after the first rename, the
 * readers find the complete <name>.tmp). */
static inline int dpl_safe_write(const char *path, const void *buf, unsigned len)
{
    char tmp[DPL_SAFE_PATH], bak[DPL_SAFE_PATH];
    if (snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp || snprintf(bak, sizeof bak, "%s.bak", path) >= (int)sizeof bak) {
        dpl_logf("[fail] safe save: the path %s is too long: not written\n", path);
        return 0;
    }
    const SceUID fd = sceIoOpen(tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) {
        dpl_logf("[fail] safe save: can't open %s (0x%08X): %s keeps its old settings\n", tmp, (unsigned)fd, path);
        return 0;
    }
    const int w = len ? sceIoWrite(fd, buf, len) : 0;
    const int s = sceIoSyncByFd(fd, 0);
    const int c = sceIoClose(fd);
    if (w != (int)len || s < 0 || c < 0) {
        dpl_logf("[fail] safe save: %s: wrote %d of %u bytes (sync 0x%08X, close 0x%08X): %s keeps its old settings\n", tmp, w,
                 len, (unsigned)s, (unsigned)c, path);
        sceIoRemove(tmp);
        return 0;
    }
    SceIoStat st;
    if (sceIoGetstat(path, &st) >= 0) {             /* the first save on a card has no <name> yet */
        sceIoRemove(bak);                           /* never ask rename to replace a file */
        const int r = sceIoRename(path, bak);
        if (r < 0) {
            dpl_logf("[fail] safe save: rename %s -> %s 0x%08X: %s keeps its old settings\n", path, bak, (unsigned)r, path);
            sceIoRemove(tmp);
            return 0;
        }
    }
    const int r = sceIoRename(tmp, path);
    if (r < 0) {
        dpl_logf("[fail] safe save: rename %s -> %s 0x%08X: the next boot reads %s\n", tmp, path, (unsigned)r, tmp);
        return 0;
    }
    return 1;
}
#endif
