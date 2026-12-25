/* dpl_character_hle.c - the port's character changer (a dev-tool menu option): the player's character model, chosen
 * from the game's character types, at once when the player is on foot and at every later level load.
 *
 * The player's character (static RE, retail addresses):
 *   - Character types are the spooler's category 2 ids 0..205 (the type table 0x30EDC0, 0x20 bytes per id, sorted by
 *     id at start-up 0x14D120, count [0x3322C4] = 206). 180 of them have a model in Characters\NYC.sp (its SSLP table
 *     maps id -> model chunk, its BINF block names each chunk's source model; the labels below). The others have no
 *     model (the spooler's 0x1B2DF0(2, id) "available" is 0; the type table's flag 0x10 is set for the available ones).
 *   - The player record [0x339AD0] (vtable at 0x14D120) holds the player's id at +0x608 (0x14C990 reads it, the
 *     setter 0x14CE10(id) also sets +0x611 and the type's flag 2). The game tells the player's character from the
 *     others by that id (0x142100, 0x1FE5F0, 0x14DBF0 compare a character's id, char+0x764, with it).
 *   - The level set-up 0xA5BD0 picks the id: [0x329A38] (the level list 0x328FE8 + 0xA50, read by 0xB2DB0) when its
 *     low word is not 0, else by the selected level's era ([0x339A40]->vtbl+0x18 = 0xB2830 -> [0x329E78]): 0 -> 29
 *     (thekid_then), else 4 (thedriver_now). It sets [0x3288D8] and 0x14CE10(id) and asks the spooler for the model:
 *     [0x339A38]->0x1B4A40(2, id, 0, 1). The level end 0xA58F0 computes the same id and drops it (0x1B4A60, same
 *     arguments). [0x329A38] is a developers' override: 0 from the static set-up 0x27F860, nothing in retail writes it.
 *   - The player's life actor (vtable 0x2EB910, [[0x339BA8] + 0x1C], set by 0xBCDB0; its load 0xC1590 reads the
 *     record's "Character Skin Type" into +0x570) makes its character through the ped handle at +0x564 (life registry
 *     type 0x86, factory 0xCDDA0, vtable 0x2EC388): init vtbl+0x34 = 0xCBA70 stores the model at handle+0x60 - for the
 *     player (handle+0x64 != 0x0EFCDAB0) the player id 0x14C990, not the skin; Spawn vtbl+0x10 = 0xCD990 makes the
 *     character from +0x60 through the character manager [0x339ACC] (0xCC030 -> 0x152410: a pooled character, LIFO
 *     free list, its init vtbl+0x38 with the model), then for the player 0xCD900: a new player controller
 *     (CreateObject(0x124), vtable 0x2EB5A0, +4 the handle) and the player registration [0x3399B4]->vtbl+0x30. It loops
 *     on [0x3399A0]->0x8E250 until the character exists. Despawn vtbl+0x14 = 0xCC3F0: the character's position into
 * (the game's instructions are left out here)
 *     The live character is handle+0x58 (its id char+0x764, its vehicle char+0x688: 0 on foot).
 *   - The "Body Snatchers" cheat (id 0, IsCheatActive 0x116020) does not move the player into another body: it makes
 *     the AI's characters (0x177350, 0x17B2A3, 0x17F80E, ...) set a timer and a target ([char+0x9C], [char+0x64] =
 *     [0x334F1C]) after an attack. Nothing in the game swaps the player's body; the swap below is the handle's own
 *     despawn and spawn with a new model.
 *
 * dpl_character_set(c, id): id 1..205 with a model (dpl_character_name(id) != NULL), or 0 = the era's own character.
 *   Writes the override [0x329A38] (every later level load uses it) and asks the spooler for the model at once. With
 *   dpl_char_now = 1 (default) it also swaps the live player when it can (dpl_character_pump): the player on foot and
 *   the model resident. Returns 2: swapped at once; 1: stored (the swap is pending: dpl_character_pump on later frames
 *   makes it - when the model is in and the player is out of the car - or the next level load does); -1: refused.
 * dpl_character_pump(c): call at every frame start while in game (cheap when nothing is pending). Makes a pending swap
 *   when the player is on foot (char+0x688 == 0) and the model is resident: the handle's despawn, 0x14CE10(id),
 *   handle+0x60 = id, its spawn, then [0x339BA8]->0xBCDB0(actor) - the old controller's destructor 0xB5050 had
 *   unregistered the player actor ([0x339BA8]->0xBCE30), the new controller's attach 0xB5190 registers only itself.
 *   For the spawn the handle's +0x68 / +0x12C get the old character's position and heading (atan2 of its forward row
 *   +0x30), its state +0x38 is held at 0 (2, taken when the player left a car (0xCAB20), would place the new character
 *   at the handle's +0xE4 point: the level's start marker) and its "initial vehicle" +0x15C at 0 (made on foot, not
 *   into that vehicle); state, heading and vehicle are put back after. The character manager's pool is LIFO: the new
 *   character takes the old one's address, and the new controller the old one's. Returns 1 when it swapped. A pending
 *   swap is dropped when a level load already made the new character, or when dpl_char_now is 0.
 *   Weapons, health and the like: whatever the handle's spawn gives; this file carries nothing else over (not checked).
 * The spooler requests: the model asked for is kept requested while it is the override (the level end drops one
 *   request of it); the old model is dropped once the live character no longer uses it. A release the spooler has no
 *   request for does nothing (0x1B4500 looks the entry up first, 0x1B2E70).
 * Call on the game thread at a frame boundary, outside the traversal (the port's frame start), with the context the
 * frame runs on, in game (state 0x93: not while a level unloads or loads, when [0x339BA8]+0x1C may still name the
 * actor being torn down): the helpers push their frames below esp and leave esp and every register as they found them. */
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

/* the game's functions through the dispatcher (no link dependency on their lifted bodies, no new roots) */
void xv_call(xctx *c, uint32_t target);

int dpl_char_now = 1;            /* 1: also swap the live player (on foot, model in); 0: only from the next level load */
uint32_t dpl_char_pending;       /* the id waiting for the swap at once, 0 none */
uint32_t dpl_char_swaps;         /* statistics: swaps made at once */

#define CHAR_IDS 206u
#define CHAR_DEFAULT_THEN 29u    /* thekid_then */
#define CHAR_DEFAULT_NOW 4u      /* thedriver_now */
#define CHAR_NOT_PLAYER 0x0EFCDAB0u

/* the model of each id: Characters\NYC.sp's SSLP table and BINF names (the source model, without .ml4) */
static const char *const char_names[CHAR_IDS] = {
    [1] = "WORKER01_THEN", [2] = "WORKER02_THEN", [3] = "WORKER03_THEN", [4] = "THEDRIVER_NOW", [5] = "UPP_W01_THEN",
    [6] = "TRUCKER_THEN", [7] = "MERC01_THEN", [8] = "MERC02_THEN", [9] = "MERC03_THEN", [10] = "MERC04_THEN",
    [11] = "MERC05_THEN", [12] = "LOW_W04_THEN", [13] = "LOW_W03_THEN", [14] = "LOW_W02_THEN", [15] = "LOW_W01_THEN",
    [16] = "HIPPY01_THEN", [17] = "HIPPY02_THEN", [18] = "HIPPY03_THEN", [19] = "C01_THEN", [20] = "C02_THEN",
    [21] = "BEATNIK01_THEN", [22] = "BEATNIK02_THEN", [23] = "B03_THEN", [24] = "B01_THEN", [29] = "THEKID_THEN",
    [34] = "CANDY_NOW", [35] = "BISHOP_THEN", [36] = "PRISONER01_THEN", [37] = "PRISONER02_THEN",
    [38] = "PRISONER03_THEN", [47] = "SWAT01_THEN", [48] = "SECURITY05_THEN", [49] = "SECURITY04_THEN",
    [50] = "SECURITY03_THEN", [51] = "SECURITY02_THEN", [52] = "SECURITY01_THEN", [53] = "COP05_THEN",
    [54] = "COP04_THEN", [55] = "COP03_THEN", [56] = "COP02_THEN", [57] = "COP01_THEN", [58] = "UCW03_NOW",
    [60] = "UCW01_NOW", [61] = "BIKER01_NOW", [62] = "BIKER02_NOW", [63] = "B01_NOW", [65] = "SG01_NOW",
    [66] = "SG02_NOW", [67] = "SG03_NOW", [68] = "SG04_NOW", [69] = "SG05_NOW", [70] = "MIB01_NOW", [71] = "MIB02_NOW",
    [72] = "MIB03_NOW", [73] = "CRIVALS03_NOW", [74] = "CRIVALS01_NOW", [75] = "CRIVALS02_NOW", [76] = "CRIVALS04_NOW",
    [77] = "CG01_NOW", [78] = "CG02_NOW", [79] = "CG03_NOW", [80] = "CG04_NOW", [81] = "CG05_NOW", [82] = "BGANG01_NOW",
    [83] = "BGANG02_NOW", [84] = "BGANG03_NOW", [85] = "HITMAN01_NOW", [86] = "COP02_NOW", [87] = "COP03_NOW",
    [88] = "COP01_NOW", [89] = "RAY_THEN", [90] = "THEMEXICAN_THEN", [91] = "RWF02_THEN", [92] = "RWF01_THEN",
    [93] = "RBF01_THEN", [94] = "PB01_THEN", [95] = "PB02_THEN", [96] = "PB03_THEN", [97] = "PIMP01_THEN",
    [98] = "PIMP02_THEN", [99] = "LIQUOR01_THEN", [103] = "RAFMARTINEZ_THEN", [104] = "CANDY_PRISON_THEN",
    [105] = "CANDY_THEN", [106] = "COL_GOON01_THEN", [107] = "COL_GOON02_THEN", [108] = "COL_GOON03_THEN",
    [109] = "COL_GOON04_THEN", [110] = "COL_GOON05_THEN", [111] = "BIKER01_THEN", [112] = "BIKER02_THEN",
    [113] = "BIKER03_THEN", [114] = "UCW02_NOW", [115] = "RWMALE_NOW", [116] = "PWMALE_NOW", [117] = "PWFEMALE_NOW",
    [118] = "PBMALE_NOW", [119] = "MCWMALE_NOW", [121] = "LOW_W03_NOW", [123] = "LOW_W01_NOW", [124] = "CMALE_NOW",
    [125] = "CFEMALE_NOW", [126] = "B02_NOW", [127] = "UPP_W05_THEN", [128] = "SWAT_NOW", [129] = "TOURIST02_NOW",
    [130] = "MCWFEMALE_NOW", [131] = "TOURIST01_NOW", [132] = "HIS01_NOW", [133] = "HIS02_NOW", [134] = "HOMELESS01_NOW",
    [135] = "HOMELESS02_NOW", [136] = "JOGGER01_NOW", [137] = "LOW_W02_NOW", [138] = "RWFEMALE_NOW",
    [139] = "CORRIGAN_THEN", [140] = "BUSINESS01_THEN", [141] = "BUSINESS02_THEN", [142] = "HOOKER01_THEN",
    [143] = "HOOKER02_THEN", [144] = "PBFEMALE01_THEN", [145] = "PBFEMALE02_THEN", [146] = "TOURIST03_NOW",
    [147] = "BUSINESS01_NOW", [148] = "BUSINESS02_NOW", [149] = "TOURIST04_NOW", [150] = "JOGGER02_NOW",
    [151] = "RWMALE01_THEN", [152] = "HOOKER01_NOW", [153] = "PRISONGUARD01_NOW", [154] = "PRISONGUARD02_NOW",
    [155] = "RWMALE02_THEN", [156] = "HOOKER02_NOW", [157] = "WORKER01_NOW", [158] = "PIMP01_NOW", [159] = "WORKER02_NOW",
    [160] = "FPED01_THEN", [161] = "FPED02_THEN", [162] = "FPED03_THEN", [163] = "FPED04_THEN",
    [164] = "STREETGANG01_NOW", [166] = "STREETGANG02_NOW", [167] = "BISHOP_NOW", [168] = "CORRIGAN_NOW",
    [169] = "MARIACORTEZ_NOW", [170] = "RAY_NOW", [172] = "THEMEXICAN_NOW", [173] = "SPUNK01_THEN",
    [174] = "SPUNK02_THEN", [175] = "SPUNK03_THEN", [176] = "SPUNK04_THEN", [177] = "SPUNK05_THEN",
    [178] = "HOOKER03_THEN", [179] = "MCB02_THEN", [180] = "MCB01_THEN", [181] = "BUSINESSWOMAN02_THEN",
    [182] = "BUSINESSWOMAN01_THEN", [183] = "OWORKER02_NOW", [184] = "OWORKER01_NOW", [185] = "WTSTUDENT02_NOW",
    [186] = "WTSTUDENT01_NOW", [187] = "PHMALE_NOW", [188] = "PHFEMALE_NOW", [189] = "MCBMALE_NOW",
    [190] = "MCBFEMALE_NOW", [191] = "BSGANG02_NOW", [192] = "BSGANG01_NOW", [193] = "PIMP02_NOW",
    [194] = "TRUCKER02_NOW", [195] = "TRUCKER01_NOW", [196] = "BUSINESSW02_NOW", [197] = "BUSINESSW01_NOW",
    [198] = "MCB02_NOW", [199] = "MCB01_NOW", [200] = "CFEMALE01_THEN", [201] = "SLINK_THEN", [202] = "SLINK_NOW",
    [203] = "RBF02_THEN", [204] = "CMALE01_THEN", [205] = "JOGGER01_THEN",
};

int dpl_character_count(void) { return (int)CHAR_IDS; }
const char *dpl_character_name(uint32_t id) { return id < CHAR_IDS ? char_names[id] : NULL; }

/* the spooler requests this file holds (ids), and the game's own request of the level's id while it is not dropped */
#define CHAR_HOLDS 4u
static uint32_t holds[CHAR_HOLDS];
static uint32_t game_id;          /* the id the level set-up asked for (0: dropped here, or not known) */
static uint32_t lvl_key;          /* the level the above belong to: [0x339C10] (the level set-up makes a new one) */

/* forget the requests and the pending swap (not needed at a level change: that is seen through [0x339C10]) */
void dpl_character_reset(void)
{
    memset(holds, 0, sizeof holds); game_id = 0; lvl_key = 0; dpl_char_pending = 0;
}

/* the player's ped handle, or 0 (no level, or not the shapes this file knows) */
static uint32_t player_handle(xctx *c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t pm = X_IMG32(0x00339BA8u);
    if (!pm) return 0;
    const uint32_t actor = X_M32(pm + 0x1Cu);
    if (!actor || X_M32(actor) != 0x002EB910u) return 0;
    const uint32_t h = X_M32(actor + 0x564u);
    if (!h || X_M32(h) != 0x002EC388u || X_M32(h + 0x64u) == CHAR_NOT_PLAYER) return 0;
    return h;
}

/* [0x339A38]->0x1B4A40 / 0x1B4A60(2, id, 0, 1): ask for / drop a character model (the level set-up's / end's call) */
static void spool(xctx *c, uint32_t fn, uint32_t id)
{
    DPL_LOCAL_BASES(c);
    X_PUSH32(1u); X_PUSH32(0u); X_PUSH32(id & 0xFFFFu); X_PUSH32(2u);
    X_PUSH32(fn == 0x001B4A40u ? 0x000A5D22u : 0x000A59C4u);
    c->r[1] = X_IMG32(0x00339A38u);
    xv_call(c, fn);
}

/* [0x339A38]->fn(2, id) for 0x1B2DF0 (the pack has it) / 0x1B3200 (resident): 1 or 0 (the character load's calls) */
static int spool_test(xctx *c, uint32_t fn, uint32_t id)
{
    DPL_LOCAL_BASES(c);
    X_PUSH32(id & 0xFFFFu); X_PUSH32(2u); X_PUSH32(fn == 0x001B2DF0u ? 0x000C1786u : 0x000C1799u);
    c->r[1] = X_IMG32(0x00339A38u);
    xv_call(c, fn);
    return (c->r[0] & 0xFFu) == 1u;
}

/* the id the level set-up would take now: the override, else the selected level's era ([0x339A40]->vtbl+0x18) */
static uint32_t level_id(xctx *c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t o = X_IMG32(0x00329A38u) & 0xFFFFu;
    if (o) return o;
    const uint32_t lm = X_IMG32(0x00339A40u);
    if (!lm) return CHAR_DEFAULT_THEN;
    X_PUSH32(0x000A5CC0u);
    c->r[1] = lm;
    xv_call(c, X_M32(X_M32(lm) + 0x18u));
    return c->r[0] ? CHAR_DEFAULT_NOW : CHAR_DEFAULT_THEN;
}

static int held(uint32_t id)
{
    for (uint32_t i = 0; i < CHAR_HOLDS; ++i) if (holds[i] == id) return 1;
    return id && id == game_id;
}

/* a new level: the level end dropped its id (one request) and the load asked for the new one */
static void sync_level(xctx *c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t key = X_IMG32(0x00339C10u);
    if (key == lvl_key) return;
    lvl_key = key;
    memset(holds, 0, sizeof holds);
    game_id = X_IMG32(0x00339AD0u) ? X_M32(X_IMG32(0x00339AD0u) + 0x608u) & 0xFFFFu : 0u;
}

/* keep requests on `live` and `want` only: ask for `want` when nothing holds it, drop the rest */
static void settle(xctx *c, uint32_t live, uint32_t want)
{
    if (want && !held(want))
        for (uint32_t i = 0; i < CHAR_HOLDS; ++i)
            if (!holds[i]) { spool(c, 0x001B4A40u, want); holds[i] = want; break; }
    for (uint32_t i = 0; i < CHAR_HOLDS; ++i)
        if (holds[i] && holds[i] != live && holds[i] != want) { spool(c, 0x001B4A60u, holds[i]); holds[i] = 0; }
    if (game_id && game_id != live && game_id != want) { spool(c, 0x001B4A60u, game_id); game_id = 0; }
}

/* the swap: despawn, the player id, the model, spawn (on foot), the player actor registered again */
static int swap_now(xctx *c, uint32_t h, uint32_t id)
{
    DPL_LOCAL_BASES(c);
    const uint32_t pm = X_IMG32(0x00339BA8u), actor = X_M32(pm + 0x1Cu), veh0 = X_M32(h + 0x15Cu), old = X_M32(h + 0x58u);
    uint32_t at[3];                                             /* where the player stands: the character's position */
    for (uint32_t i = 0; i < 3u; ++i) at[i] = X_M32(old + 0x40u + 4u * i);
    const float fx = X_MF32(old + 0x30u), fz = X_MF32(old + 0x38u);   /* and faces: its forward row */
    X_PUSH32(0x000C35D3u); c->r[1] = h;                         /* despawn: handle vtbl+0x14 = 0xCC3F0 */
    xv_call(c, X_M32(X_M32(h) + 0x14u));
    if (X_M32(h + 0x58u)) return 0;                             /* (it keeps a character only when it had none) */
    /* the spawn makes the character at +0x68 facing +0x12C, or - state +0x38 == 2, which the handle takes when the
     * player has left a car (0xCAB20) - at its +0xE4 point (the level's start marker); held at 0 for the spawn */
    const uint32_t state0 = X_M32(h + 0x38u), head0 = X_M32(h + 0x12Cu);
    for (uint32_t i = 0; i < 3u; ++i) X_W32(h + 0x68u + 4u * i) = at[i];
    X_W32(h + 0x74u) = 0x3F800000u;
    { const float hd = atan2f(fx, fz); uint32_t u; memcpy(&u, &hd, 4); X_W32(h + 0x12Cu) = u; }
    X_W32(h + 0x38u) = state0 == 3u ? state0 : 0u;
    X_PUSH32(id); X_PUSH32(0x000A5D0Bu);                        /* [0x339AD0]->0x14CE10(id): the player's id */
    c->r[1] = X_IMG32(0x00339AD0u);
    xv_call(c, 0x0014CE10u);
    X_W32(0x003288D8u) = id;                                    /* (the level set-up's copy of it) */
    X_W32(h + 0x60u) = id;
    X_W32(h + 0x15Cu) = 0u;                                     /* made on foot, not into the "initial vehicle" */
    X_PUSH32(0x000C1BCEu); c->r[1] = h;                         /* spawn: handle vtbl+0x10 = 0xCD990 */
    xv_call(c, X_M32(X_M32(h) + 0x10u));
    X_W32(h + 0x15Cu) = veh0;
    X_W32(h + 0x38u) = state0; X_W32(h + 0x12Cu) = head0;
    /* the old controller's destructor (0xB5050) unregistered the player ([0x339BA8]->0xBCE30: +8 and +0x1C = 0); the
     * new one's attach (0xB5190) registers itself (+8, 0xBCE80, the camera's target) but not the actor, which the
     * character load sets once (0xC16C3): [0x339BA8]->0xBCDB0(actor) */
    if (!X_M32(pm + 0x1Cu)) {
        X_PUSH32(actor); X_PUSH32(0x000C16C8u);
        c->r[1] = pm;
        xv_call(c, 0x000BCDB0u);
    }
    const uint32_t ch = X_M32(h + 0x58u);
    return ch && X_M32(ch + 0x764u) == id && X_M32(pm + 0x1Cu) == actor;
}

int dpl_character_pump(xctx *c)
{
    if (!dpl_char_pending || !c) return 0;
    DPL_LOCAL_BASES(c);
    const uint32_t h = player_handle(c);
    if (!h || !X_IMG32(0x00339A38u) || !X_IMG32(0x00339AD0u) || !X_IMG32(0x00339ACCu) || !X_IMG32(0x003399B4u)) return 0;
    uint32_t keep[8];
    memcpy(keep, c->r, sizeof keep);
    int ret = 0;
    sync_level(c);
    const uint32_t id = dpl_char_pending, ch = X_M32(h + 0x58u), live = X_M32(h + 0x60u);
    if (live == id || !dpl_char_now) {
        dpl_char_pending = 0;                                   /* a load made it already / at once switched off */
    } else if (ch && X_M32(ch + 0x764u) == live && !X_M32(ch + 0x688u) && X_M32(h + 0x38u) != 3u) {
        if (!spool_test(c, 0x001B3200u, id)) {                  /* not in yet: keep the request */
            settle(c, live, id);
        } else if (swap_now(c, h, id)) {
            dpl_char_pending = 0; ++dpl_char_swaps; ret = 1;
            settle(c, id, level_id(c));
        } else {
            dpl_char_pending = 0;                               /* (not expected: see the harness checks) */
            ret = -1;
        }
    }
    memcpy(c->r, keep, sizeof keep);
    return ret;
}

int dpl_character_set(xctx *c, uint32_t id)
{
    if (!c || id >= CHAR_IDS || (id && !char_names[id])) return -1;
    DPL_LOCAL_BASES(c);
    uint32_t keep[8];
    memcpy(keep, c->r, sizeof keep);
    const uint32_t h = player_handle(c);
    int ret = 1;
    if (h && X_IMG32(0x00339A38u) && X_IMG32(0x00339AD0u) && X_IMG32(0x00339C10u)) {
        if (id && !spool_test(c, 0x001B2DF0u, id)) {            /* not in this city's pack: the load would spin */
            memcpy(c->r, keep, sizeof keep);
            return -1;
        }
        X_W32(0x00329A38u) = id;                                /* every later level load */
        sync_level(c);
        const uint32_t want = level_id(c), live = X_M32(h + 0x60u);
        settle(c, live, want);
        dpl_char_pending = dpl_char_now && want != live ? want : 0u;
        memcpy(c->r, keep, sizeof keep);
        if (dpl_character_pump(c) == 1) ret = 2;
    } else {
        X_W32(0x00329A38u) = id;                                /* no level yet: the next load takes it */
    }
    memcpy(c->r, keep, sizeof keep);
    return ret;
}

/* the override (0: the era's own character) */
uint32_t dpl_character_get(xctx *c)
{
    DPL_LOCAL_BASES(c);
    return X_IMG32(0x00329A38u) & 0xFFFFu;
}
