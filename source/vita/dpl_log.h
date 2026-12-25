/* dpl_log.h - the DPL Vita port's log: ux0:data/DPLVita/dpl.log (buffered) and sceClibPrintf, which a
 * network logger plugin (PrincessLog / NetLoggingMgr) streams to a PC as it happens. */
#pragma once
void dpl_log_open(const char *path);
void dpl_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void dpl_log_write(const char *text, unsigned length);
void dpl_log_flush(void);              /* write the buffer out (no card commit) */
void dpl_log_sync(void);               /* flush and commit to the card (exit) */
void dpl_log_space_ahead(int on);      /* PO-21: at boot: the card's room; on: 8 MB of zeros at the log's end, so play does not grow it */
extern int dpl_log_ahead;               /* PO-21: menu row LOG SPACE AHEAD (default 0); acts at the next boot */
void dpl_log_syscensus(void);          /* QC0: once at boot - the active taiHEN config.txt, the Vita's uptime */
