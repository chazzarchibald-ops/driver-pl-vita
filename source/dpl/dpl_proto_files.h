/* dpl_proto_files.h - where the prototype's videos and music are (port, 2026-12-24): dpl_proto_files.c */
#ifndef DPL_PROTO_FILES_H
#define DPL_PROTO_FILES_H
#include <stdint.h>
/* the prototype's data at (archive "Lnn", offset): 1 and its file + place in it, 0 when the user has neither form of it */
int dpl_proto_where(const char *arch, uint32_t off, char *path, unsigned cap, uint32_t *poff);
int dpl_proto_have(const char *arch, uint32_t off);   /* the same question without the path (lists: no file opened an entry) */
#endif
