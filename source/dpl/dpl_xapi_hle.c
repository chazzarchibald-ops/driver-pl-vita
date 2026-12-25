/* dpl_xapi_hle.c - XAPI calls DPL makes that Xita's Halo layer never needed (profile function_overrides).
 *
 * XInputGetCapabilities 0x002E1C54 (HANDLE, PXINPUT_CAPABILITIES) -> DplXInputGetCapabilities.
 * The game opens the pad (Xita's XInputOpen returns the token 0x00777701 for port 0), then asks for its
 * capabilities (0x001D4C3E) and keeps it only when that succeeds with SubType bit 0 set (a gamepad: device
 * type 5); otherwise it closes it again. The recompiled original dereferences the handle as XAPI's device
 * object, which Xita's token is not, so it failed and every press was ignored.
 *
 * XINPUT_CAPABILITIES is packed, 25 bytes (the original clears 6 dwords and a byte): SubType +0, Reserved
 * +1, In.Gamepad +3 (wButtons, bAnalogButtons[8], sThumbLX/LY/RX/RY), Out.Rumble +21 (wLeft, wRight). A
 * real controller reports every bit it has; so does this. */
#include <stdlib.h>
#include <string.h>
#include "xk.h"

/* Boot-time patches of the game image, applied once the image is in guest memory (xk_thunks_init).
 *
 * DPL_DEV_MENU=1: the developer front end. The game loads its menus through the GUI manager
 * ([0x339A44]->vtbl+0x1C("GUI\FRONTEND", 2, 0) at 0x000FAF36); the PC version keeps a developer menu set
 * beside it, which DPLFusionFix restores by renaming GUI/Frontend to GUI/Dev. Same idea here: the string
 * at 0x002F14CC becomes "GUI\DEV" (it fits in place). Whether the retail Xbox disc still carries that menu
 * set is what this is for finding out. */
void dpl_boot_patches(void)
{
    const char *e = getenv("DPL_DEV_MENU");
    if (e && atoi(e)) {
        static const char frontend[] = "GUI\\FRONTEND", dev[13] = "GUI\\DEV";
        char cur[sizeof frontend];
        x_guest_read(cur, 0x002F14CCu, sizeof cur);
        if (!memcmp(cur, frontend, sizeof frontend)) {
            x_guest_write(0x002F14CCu, dev, sizeof dev);
            XK_LOG("[dpl] DPL_DEV_MENU: front end GUI\\FRONTEND -> GUI\\DEV\n");
        } else {
            XK_LOG("[dpl] DPL_DEV_MENU: the front-end string at 002F14CC is not GUI\\FRONTEND - not patched\n");
        }
    }
}

#define XINPUT_DEVSUBTYPE_GC_GAMEPAD 0x01
#define ERROR_DEVICE_NOT_CONNECTED   1167u

void xv_hle_DplXInputGetCapabilities(xctx *c)
{
    uint32_t handle = X_ARG(0), caps = X_ARG(1);
    if ((handle != 0x00777701u && handle != 0x00777702u) || !caps) { c->r[0] = ERROR_DEVICE_NOT_CONNECTED; X_RET(2); }
    uint8_t b[25];
    memset(b, 0, sizeof b);
    b[0] = XINPUT_DEVSUBTYPE_GC_GAMEPAD;
    b[3] = 0xFF; b[4] = 0x00;                      /* wButtons: d-pad, start, back, both thumbs */
    memset(b + 5, 0xFF, 8);                        /* the eight analog buttons */
    memset(b + 13, 0xFF, 8);                       /* thumb sticks: full resolution */
    memset(b + 21, 0xFF, 4);                       /* rumble motors */
    x_guest_write(caps, b, sizeof b);
    { static unsigned n; if (n++ < 4) XK_LOG("[pad] XInputGetCapabilities(%08X) -> gamepad\n", handle); }
    c->r[0] = 0;
    X_RET(2);
}
