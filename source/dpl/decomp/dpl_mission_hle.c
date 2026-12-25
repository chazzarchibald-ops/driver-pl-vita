/* dpl_mission_hle.c - the port's level select and mission jump (dev-tool menu options), by the game's own sequences.
 *
 * The level list (static RE, retail addresses):
 *   - Cities\Levels.txt (driver4.L00) is parsed at every level load by 0xB35B0 (InitialisationData\LevelList.cpp)
 *     into the list object 0x328FE8: +0 the selected index, +4 the count, records [0x328EE8 + 4 i] (0x4E8 bytes each:
 *     +8 name, +0x28 city, +0x68 BaseLifeEvent, +4 flags (bit 3: StartPosition at +0x2A8), +0x438 Era (1 THEN),
 *     +0x4BC / +0x4C0 CompleteMissions (count, u16 ids)), STARTPOINTS at +0x88 (0x50 each, dev start point index
 *     +0xA4C = 0x329A34, -1). The selected record is copied to 0x329A40 (0xB2BE0, no bound check) and the list freed
 *     again (0xB3700). The retail file still has the developers' 42 levels (table below): 0 NYC Now, 1 NYC Then
 *     ("the main game will assume NOW is the first entry and THEN is the second"), 2-5 the no-missions / no-cops
 *     cities, 6-38 one level per story mission, 39-41 incidentals and a demo.
 *   - The loader 0xFB850 (the state that loads a level) selects [0x30D6E0] when it is not -1, else the era P+0x13BC
 *     (P = [0x339B8C]), through the level manager [0x339A40] (vtable 0x2EB2D8: +8 select = 0xB2BE0, +0x10 start
 *     override = 0xB2800, +0x48 / +0x4C start position, +0x18 era). The pause menu's event handler 0xA3EF0 (vtable
 *     0x2EA558) takes "levelswitch_N": [0x30D6E0] = N, [0x30B924]->vtbl+8(0x99), state 0x98 (unload, then load).
 *     "reload" does the same with -1. The era switch (dpl_era_hle.c) is "levelswitch_0/1" after setting P+0x13BC.
 *   - At the level set-up 0xA5BD0 the game marks the record's CompleteMissions complete: 0xBB1B0 (ecx = the life
 *     progression [0x32BBB4]) sets state 3 for each id in its mission list +0xD4 = { count, { id, state } x n }
 *     (find, else append). States seen: 1 available, 2 not yet, 3 complete, 5 under way. The list keeps its edits
 *     across a plain reload (its backup copy at +0x8DC is restored, 0xBB140, only when [0x30C644] is set: a retry).
 *   - The start position: the player character's load 0xC1590 asks the level manager (+0x4C = 0xB2870): the override
 *     (+0x34 / +0x38; the loader sets it from the save's safehouse index P+0x13C0 through the table 0x337FB0, every
 *     load, when P+0x13C0 != -1), else the record's StartPosition, else STARTPOINTS[[0x329A34]]. In the same load the
 *     player's starting car takes the type [0x30BF4C] when that is not -1 (0xF6610; data, -1, nothing writes it in
 *     retail: the developers' front end did).
 *
 * What loads on the retail disc: levels 0 and 1 only. The other levels name BaseLifeEvent scripts (Base_Wheelman.mpc,
 * NYC_NOW_NO_MISSIONS.mpc, ...) that are on no packing list of the mission packs (driver4.L00's build logs list
 * base_01.mpc and the missions' *_root.mpc only), and their no-missions / no-cops spool files are not in the IMG index.
 * So a level switch to 2..41 is refused unless dpl_level_any = 1 (for an experiment on the device; expect a failed load).
 *
 * dpl_level_switch(c, level): the "levelswitch_<level>" event alone (the pause menu's path; the era stays as it is).
 * dpl_mission_jump(c, level), level 6..38, EXPERIMENTAL (not run on the device): what the developers' mission level
 *   did, on the shipping script: the level's CompleteMissions marked complete by the game's own 0xBB1B0 (the selected
 *   record's list swapped in for the call, then put back), then the era switch to the level's era (dpl_era_switch:
 *   P+0x13BC, the checkpoint copies, "levelswitch_<era>"). The player starts where the save says (the safehouse), not
 *   at the level's StartPosition (kept in the table for the port: dpl_level_start). Whether the shipping base_01 script
 *   then offers the mission is for the device to show.
 * dpl_start_vehicle(c, model): the player's starting car on the next level load ([0x30BF4C]; -1 = the script's own).
 * Call on the game thread at a frame boundary, outside the traversal (the port's frame start), with the context the
 * frame runs on; esp and every register are left as found. The load itself happens in the following frames. */
#include <stdint.h>
#include <string.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

void xv_call(xctx *c, uint32_t target);
int dpl_era_switch(xctx *c, int era);   /* src/dpl_era_hle.c */

#define DPL_LEVELS 42
typedef struct {
    const char *name;
    int era;                  /* 0 NOW, 1 THEN */
    int done_n;               /* CompleteMissions */
    float start[3];           /* StartPosition (0 0 0: none) */
    uint16_t done[20];
} dpl_level_info;

/* Cities\Levels.txt of the retail disc (driver4.L00), in file order */
static const dpl_level_info level_info[DPL_LEVELS] = {
    /*  0 */ { "NYC Now", 0, 0, { 0.0f, 0.0f, 0.0f }, { 0 } },
    /*  1 */ { "NYC Then", 1, 0, { 0.0f, 0.0f, 0.0f }, { 0 } },
    /*  2 */ { "NYC Now - No Missions", 0, 0, { 0.0f, 0.0f, 0.0f }, { 0 } },
    /*  3 */ { "NYC Now - No Cops", 0, 0, { 0.0f, 0.0f, 0.0f }, { 0 } },
    /*  4 */ { "NYC Then - No Missions", 1, 0, { 0.0f, 0.0f, 0.0f }, { 0 } },
    /*  5 */ { "NYC Then - No Cops", 1, 0, { 0.0f, 0.0f, 0.0f }, { 0 } },
    /*  6 */ { "1.1 Nickel and Dime", 1, 0, { 0.0f, 0.0f, 0.0f }, { 0 } },
    /*  7 */ { "1.2 Wheelman", 1, 1, { 2447.5f, 41.6f, -4369.6f }, { 15 } },
    /*  8 */ { "1.3 Gunman", 1, 2, { 2087.8f, 1.7f, 1011.2f }, { 15, 18 } },
    /*  9 */ { "1.35 Pay Ray", 1, 3, { 4567.7f, 19.7f, -547.7f }, { 15, 18, 20 } },
    /* 10 */ { "1.4 Hot Wheels", 1, 5, { 3641.7f, 1.7f, 1321.9f }, { 15, 18, 20, 444, 457 } },
    /* 11 */ { "2.1 Bread Run/ Pot 2", 1, 6, { -49.6f, 21.5f, -2122.7f }, { 15, 18, 20, 444, 457, 22 } },
    /* 12 */ { "M 2.2 Last Chance", 1, 7, { -1525.6f, 1.8f, 2650.0f }, { 15, 18, 20, 444, 457, 22, 25 } },
    /* 13 */ { "2.3 Repoman", 1, 8, { 3723.0f, 11.9f, 2030.6f }, { 15, 18, 20, 444, 457, 22, 25, 27 } },
    /* 14 */ { "3.1 Rosalita/ Pot3", 1, 9, { 3057.6f, 2.2f, 760.8f }, { 15, 18, 20, 444, 457, 22, 25, 27, 29 } },
    /* 15 */ { "3.2 Circuit Breaker", 1, 10, { 2450.7f, 41.7f, -4392.3f }, { 15, 18, 20, 444, 457, 22, 25, 27, 29, 34 } },
    /* 16 */ { "4.1 Paddy Wagon/ Pot4", 1, 11, { 3461.7f, 12.3f, -1017.0f }, { 15, 18, 20, 444, 457, 22, 25, 27, 29, 34, 36 } },
    /* 17 */ { "4.2 Turning the Screw", 1, 12, { -2249.8f, 12.3f, 1272.8f }, { 15, 18, 20, 444, 457, 22, 25, 27, 29, 34, 36, 43 } },
    /* 18 */ { "4.3 Jail Break", 1, 13, { 4564.2f, 21.4f, -548.3f }, { 15, 18, 20, 444, 457, 22, 25, 27, 29, 34, 36, 43, 45 } },
    /* 19 */ { "5.1 Air Mail/ POT5", 1, 14, { -3547.0f, 2.3f, -1787.0f }, { 15, 18, 20, 444, 457, 22, 25, 27, 29, 34, 36, 43, 45, 47 } },
    /* 20 */ { "6.3 GiftWrapped", 1, 18, { 4101.0f, 11.8f, -615.0f }, { 15, 18, 20, 444, 457, 22, 25, 27, 29, 34, 36, 43, 45, 47, 51, 54, 58, 62 } },
    /* 21 */ { "7.1 Kidnap /POT7", 1, 19, { 1111.0f, 9.9f, 1897.0f }, { 15, 18, 20, 444, 457, 22, 25, 27, 29, 34, 36, 43, 45, 47, 51, 54, 58, 62, 64 } },
    /* 22 */ { "7.2 Ransom", 1, 20, { 1107.0f, 9.9f, 1898.0f }, { 15, 18, 20, 444, 457, 22, 25, 27, 29, 34, 36, 43, 45, 47, 51, 54, 58, 62, 64, 67 } },
    /* 23 */ { "8.1 The Mexican", 0, 0, { 0.0f, 0.0f, 0.0f }, { 0 } },
    /* 24 */ { "8.2 TailGate", 0, 1, { 2462.0f, 41.0f, -4369.0f }, { 81 } },
    /* 25 */ { "9.2 Gauntlet", 0, 3, { 1072.3f, 3.7f, 4166.9f }, { 81, 84, 96 } },
    /* 26 */ { "9.3 Riding Shotgun", 0, 4, { 2177.1f, 12.9f, -718.0f }, { 81, 84, 89, 96 } },
    /* 27 */ { "9.4 Candy", 0, 5, { -2069.1f, 84.4f, -3191.4f }, { 81, 84, 89, 91, 96 } },
    /* 28 */ { "9.5 Attack 1/ Pot9", 0, 2, { -2836.5f, 1.8f, -712.3f }, { 81, 84 } },
    /* 29 */ { "10.2 Ram Raider", 0, 3, { 2449.5f, 43.0f, -3994.2f }, { 81, 84, 107 } },
    /* 30 */ { "10.3 Rush Hour", 0, 2, { 3392.5f, 3.0f, -73.9f }, { 81, 84 } },
    /* 31 */ { "10.4 Slink", 0, 5, { -15.5f, 21.6f, -2121.4f }, { 81, 84, 100, 102, 107 } },
    /* 32 */ { "10.5 Attack2/ Pot 10", 0, 2, { 2449.5f, 43.0f, -3994.2f }, { 81, 84 } },
    /* 33 */ { "11.1 Gate Crasher", 0, 5, { -250.4f, 3.0f, 2972.3f }, { 81, 84, 96, 102, 107 } },
    /* 34 */ { "11.3 Bishop", 0, 7, { -1968.4f, 57.0f, -2304.5f }, { 81, 84, 96, 102, 107, 109, 116 } },
    /* 35 */ { "11.4 Attack3/ Pot 11", 0, 5, { 3623.6f, 11.8f, -497.8f }, { 81, 84, 96, 102, 107 } },
    /* 36 */ { "12.1 Homewrecker/ Pot 12", 0, 14, { 7.0f, 2.2f, -1804.0f }, { 81, 84, 89, 91, 94, 96, 98, 100, 102, 105, 107, 109, 113, 116 } },
    /* 37 */ { "12.3 Bear Cage", 0, 14, { 707.0f, 1.8f, 925.0f }, { 81, 84, 89, 91, 94, 96, 98, 100, 102, 105, 107, 109, 113, 116 } },
    /* 38 */ { "12.4 Corrigan", 0, 16, { 7.0f, 2.2f, -1804.0f }, { 81, 84, 89, 91, 94, 96, 98, 100, 102, 105, 107, 109, 113, 116, 118, 124 } },
    /* 39 */ { "Incidentals Then", 1, 0, { 0.0f, 0.0f, 0.0f }, { 0 } },
    /* 40 */ { "Incidentals Now", 0, 0, { 0.0f, 0.0f, 0.0f }, { 0 } },
    /* 41 */ { "Demo", 1, 0, { 0.0f, 0.0f, 0.0f }, { 0 } },
};

int dpl_level_any = 0;            /* 1: allow levelswitch to 2..41 (their scripts are not on the disc) */
uint32_t dpl_level_switches, dpl_mission_jumps;   /* statistics */

int dpl_level_count(void) { return DPL_LEVELS; }
const char *dpl_level_name(int level) { return level >= 0 && level < DPL_LEVELS ? level_info[level].name : ""; }
int dpl_level_era(int level) { return level >= 0 && level < DPL_LEVELS ? level_info[level].era : -1; }
const float *dpl_level_start(int level)
{
    if (level < 0 || level >= DPL_LEVELS) return NULL;
    const float *s = level_info[level].start;
    return s[0] != 0.0f || s[1] != 0.0f || s[2] != 0.0f ? s : NULL;
}

/* flow->vtbl[+0x10](name, 0): the event / flow system's send (as the life-event action 0xEB380 sends levelswitch_%d) */
static void send_event(xctx *c, const char *name)
{
    DPL_LOCAL_BASES(c);
    const uint32_t flow = X_IMG32(0x00339948u), n = (uint32_t)strlen(name) + 1u;
    const uint32_t buf = (c->r[4] - 0x80u) & ~3u;
    for (uint32_t i = 0; i < n; ++i) DPL_SW8(buf + i) = (uint8_t)name[i];
    c->r[4] = buf;
    X_PUSH32(0u); X_PUSH32(buf); X_PUSH32(0x000EB44Cu);
    c->r[1] = flow;
    xv_call(c, X_M32(X_M32(flow) + 0x10u));
}

int dpl_level_switch(xctx *c, int level)
{
    DPL_LOCAL_BASES(c);
    if (level < 0 || level >= DPL_LEVELS || (level > 1 && !dpl_level_any)) return -1;
    if (!X_IMG32(0x00339948u)) return 0;
    uint32_t keep[8];
    memcpy(keep, c->r, sizeof keep);
    char name[16] = "levelswitch_";
    if (level >= 10) { name[12] = (char)('0' + level / 10); name[13] = (char)('0' + level % 10); name[14] = 0; }
    else { name[12] = (char)('0' + level); name[13] = 0; }
    send_event(c, name);
    memcpy(c->r, keep, sizeof keep);
    ++dpl_level_switches;
    return 1;
}

int dpl_mission_jump(xctx *c, int level)
{
    DPL_LOCAL_BASES(c);
    if (level < 6 || level > 38) return -1;
    const dpl_level_info *L = &level_info[level];
    const uint32_t lp = X_IMG32(0x0032BBB4u), P = X_IMG32(0x00339B8Cu);
    if (!lp || !P || !X_IMG32(0x00339948u)) return 0;
    const uint32_t list = X_M32(lp + 0xD4u);
    if (!list || X_M32(list) + (uint32_t)L->done_n > 255u) return 0;
    uint32_t keep[8];
    memcpy(keep, c->r, sizeof keep);
    /* the selected record's CompleteMissions (0x329A40 + 0x4BC / + 0x4C0) for the call, then put back */
    uint16_t saved_ids[20];
    const uint32_t saved_n = X_M32(0x00329EFCu);
    for (int i = 0; i < 20; ++i) saved_ids[i] = X_M16(0x00329F00u + 2u * (uint32_t)i);
    X_W32(0x00329EFCu) = (uint32_t)L->done_n;
    for (int i = 0; i < L->done_n; ++i) X_W16(0x00329F00u + 2u * (uint32_t)i) = L->done[i];
    X_PUSH32(0x000A5BF3u);                       /* [0x32BBB4]->0xBB1B0(): its ids set to state 3 */
    c->r[1] = lp;
    xv_call(c, 0x000BB1B0u);
    X_W32(0x00329EFCu) = saved_n;
    for (int i = 0; i < 20; ++i) X_W16(0x00329F00u + 2u * (uint32_t)i) = saved_ids[i];
    memcpy(c->r, keep, sizeof keep);
    const int r = dpl_era_switch(c, L->era);     /* P+0x13BC, the checkpoint copies, levelswitch_<era> */
    if (r == 1) ++dpl_mission_jumps;
    return r;
}

int dpl_start_vehicle(xctx *c, int model)
{
    DPL_LOCAL_BASES(c);
    if (model < -1 || model > 0xC8) return -1;
    X_W32(0x0030BF4Cu) = (uint32_t)model;
    return 1;
}
