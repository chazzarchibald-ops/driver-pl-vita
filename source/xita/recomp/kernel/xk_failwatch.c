/* xk_failwatch.c - what fails without saying so.
 *
 * Every kernel export that returns an NTSTATUS is called through XV_HLE_CALL_NT (generated, see
 * xita_recomp.py), which hands a negative status to xv_fail_nt with the guest return address of the call.
 * The generated do-nothing stubs (xv_stubs_default.c: they return 0 and do nothing, which is how
 * DirectSoundCreateStream once "succeeded" with no stream) report their first call through
 * xv_trace_call -> xv_fail_stub, and the game's own Win32 layer reports each failure it turns into a
 * last-error through RtlNtStatusToDosError -> xv_fail_dos.
 *
 * Each distinct (function, status, caller) is logged once when it first happens, as "[fail] ..."; every
 * 30 s a summary lists the ones that happened again since, with counts. XV_FAILWATCH=0 turns it off. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xk.h"

#define FW_MAX 512
typedef struct { const char *name; uint32_t status, caller; uint32_t count, reported; } fw_ent;
static fw_ent g_fw[FW_MAX];
static unsigned g_nfw, g_fw_dropped;
static int g_fw_on = -1;
static uint64_t g_fw_last;

static int fw_on(void)
{
    if (g_fw_on < 0) { const char *e = getenv("XV_FAILWATCH"); g_fw_on = !e || atoi(e) != 0; }
    return g_fw_on;
}

const char *xv_ntstatus_name(uint32_t s)
{
    switch (s) {
    case 0x80000005u: return "BUFFER_OVERFLOW";
    case 0x80000006u: return "NO_MORE_FILES";
    case 0x8000001Au: return "NO_MORE_ENTRIES";
    case 0xC0000001u: return "UNSUCCESSFUL";
    case 0xC0000002u: return "NOT_IMPLEMENTED";
    case 0xC0000003u: return "INVALID_INFO_CLASS";
    case 0xC0000004u: return "INFO_LENGTH_MISMATCH";
    case 0xC0000005u: return "ACCESS_VIOLATION";
    case 0xC0000008u: return "INVALID_HANDLE";
    case 0xC000000Du: return "INVALID_PARAMETER";
    case 0xC000000Eu: return "NO_SUCH_DEVICE";
    case 0xC000000Fu: return "NO_SUCH_FILE";
    case 0xC0000010u: return "INVALID_DEVICE_REQUEST";
    case 0xC0000011u: return "END_OF_FILE";
    case 0xC0000017u: return "NO_MEMORY";
    case 0xC0000022u: return "ACCESS_DENIED";
    case 0xC0000023u: return "BUFFER_TOO_SMALL";
    case 0xC0000024u: return "OBJECT_TYPE_MISMATCH";
    case 0xC0000033u: return "OBJECT_NAME_INVALID";
    case 0xC0000034u: return "OBJECT_NAME_NOT_FOUND";
    case 0xC0000035u: return "OBJECT_NAME_COLLISION";
    case 0xC000003Au: return "OBJECT_PATH_NOT_FOUND";
    case 0xC0000043u: return "SHARING_VIOLATION";
    case 0xC000007Fu: return "DISK_FULL";
    case 0xC000009Au: return "INSUFFICIENT_RESOURCES";
    case 0xC00000BAu: return "FILE_IS_A_DIRECTORY";
    case 0xC00000BBu: return "NOT_SUPPORTED";
    case 0xC0000101u: return "DIRECTORY_NOT_EMPTY";
    case 0xC0000103u: return "NOT_A_DIRECTORY";
    case 0xC000011Fu: return "TOO_MANY_OPENED_FILES";
    case 0xC0000120u: return "CANCELLED";
    case 0xC0000185u: return "IO_DEVICE_ERROR";
    default: return "";
    }
}

static void fw_summary(void)
{
    uint64_t now = xk_os_monotonic_us();
    if (!g_fw_last) g_fw_last = now;
    if (now - g_fw_last < 30000000u) return;
    g_fw_last = now;
    unsigned shown = 0;
    for (unsigned i = 0; i < g_nfw; ++i) {
        fw_ent *e = &g_fw[i];
        if (e->count == e->reported) continue;
        if (shown++ < 40) {
            const char *sn = xv_ntstatus_name(e->status);
            xk_os_log("[fail] since last: %s -> %08X%s%s from %08X: +%u (%u in all)\n", e->name, e->status, *sn ? " " : "", sn,
                      e->caller, e->count - e->reported, e->count);
        }
        e->reported = e->count;
    }
    if (g_fw_dropped) xk_os_log("[fail] (%u more distinct failures not tracked: table full)\n", g_fw_dropped);
}

static fw_ent *fw_note(const char *name, uint32_t status, uint32_t caller, int *fresh)
{
    *fresh = 0;
    for (unsigned i = 0; i < g_nfw; ++i) {
        fw_ent *e = &g_fw[i];
        if (e->name == name && e->status == status && e->caller == caller) { e->count++; return e; }
    }
    if (g_nfw >= FW_MAX) { g_fw_dropped++; return NULL; }
    fw_ent *e = &g_fw[g_nfw++];
    e->name = name; e->status = status; e->caller = caller; e->count = 1; e->reported = 1;
    *fresh = 1;
    return e;
}

/* XV_HLE_CALL_NT: kernel export `name` returned `status` (negative) to the call returning to `caller` */
void xv_fail_nt(const char *name, uint32_t caller, uint32_t status)
{
    if (!fw_on()) return;
    int fresh;
    fw_note(name, status, caller, &fresh);
    if (fresh) {
        const char *sn = xv_ntstatus_name(status);
        xk_os_log("[fail] %s -> %08X%s%s (called from %08X)\n", name, status, *sn ? " " : "", sn, caller);
    }
    fw_summary();
}

/* the first call of each generated do-nothing stub (by name; the summary counts every call) */
void xv_fail_stub(const char *name, uint32_t caller)
{
    if (!fw_on()) return;
    int fresh;
    fw_note(name, 0, 0, &fresh);
    if (fresh) xk_os_log("[fail] stub %s (first called from %08X): does nothing, returns 0\n", name, caller);
    /* The sound path calls stubs many times a frame, and the summary's clock read is a kernel call: look at the clock on
     * the first call of a stub and on every 64th call only. Every call is still counted above. Real failures (xv_fail_nt,
     * xv_fail_dos) are rare and look at it every time, so their repeats are never held back by this. */
    static unsigned calls;
    if (fresh || !(++calls & 63u)) fw_summary();
}

/* RtlNtStatusToDosError(status): the game's Win32 layer is about to report a failure. `chain` holds the
 * code addresses found on the stack above the call (the Win32 function, then who called it). */
void xv_fail_dos(uint32_t status, const uint32_t *chain, unsigned n)
{
    if (!fw_on()) return;
    int fresh;
    uint32_t key = n > 1 ? chain[1] : n ? chain[0] : 0;            /* the API's caller tells the uses apart */
    fw_note("Win32 error", status, key, &fresh);
    if (fresh) {
        char b[160]; int k = 0;
        for (unsigned i = 0; i < n && k < 140; ++i) k += snprintf(b + k, sizeof b - k, " %08X", chain[i]);
        const char *sn = xv_ntstatus_name(status);
        xk_os_log("[fail] Win32 error from status %08X%s%s, call chain:%s\n", status, *sn ? " " : "", sn, b);
    }
    fw_summary();
}

void xv_fail_report(void) { if (fw_on()) fw_summary(); }
