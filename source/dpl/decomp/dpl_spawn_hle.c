/* dpl_spawn_hle.c - the port's car spawner (a dev-tool menu option): a vehicle of a given model at a position, made
 * by the game's own sequence - by default as a mission script's vehicle, which the player can get into.
 *
 * How the game makes a car (static RE, retail addresses):
 *   - The vehicle system is the type-0xC2 object VS = [0x339C10] - 4 (created by the level set-up 0xA5BD0; vtable
 *     0x2F7938: +4 Destroy 0x2299E0, +8 create from a saved state 0x22A9C0, +0xC Create 0x22A4B0). Its cars are the
 *     list VS+0x10 (12-byte entries {car, physics body, flag}, count VS+0x190, 32 at most; Create appends).
 *   - Create 0x22A4B0 (thiscall ecx = VS, 10 stack arguments, ret 0x28): (&out, model, x, y, z, w, heading, road,
 *     ground, keep). model: the vehicle type, the line of Vehicles\Vehicles.txt (0 00_albion .. 95 00_olympic_punk;
 *     the game's own table [0x32D680], 0x84-byte entries, count [0x32D67C]). heading: radians about +y,
 *     atan2(forward x, forward z). road: onto the nearest road ([0x339A74]->0x18BDE0). ground: a ray from 1 above the
 *     point, 6 down. A model that is not resident is replaced by the first resident one (0x229AF0).
 *   - Who the player can get into: the on-foot target search (character method 0x143290 -> 0x18DA60 -> the gather
 *     [0x339AD4]->0x156310(point, radius)) lists only traffic's records' cars (the 9 pools of [0x3399AC], 0x4B300 /
 *     0x4BAC0), traffic's parked slots (0x4B340 / 0x4BBC0) and the mission scripts' vehicles (the life vehicles
 *     registered in [0x339BD0]+0x84 by 0xBEEB0, 32 at most). A bare Create's car is in none of them: the player can't
 *     get in. Traffic's own route (0x50FE0, the garage's) does not keep an unoccupied car: its update hands a
 *     driverless record to the parked system (0x4CF80), and the car is gone within a few frames.
 *   - A mission's vehicle is a life vehicle (life registry type 0x87: 0x1CAF80 -> factory 0xD07C0, which returns the
 *     object + 4; primary vtable 0x2ECA80). The vehicle actor (0xC4880) makes it and calls its init vtbl+0x34 =
 *     0xCECD0(&out, &matrix, model, [[0x33999C]+4], &position, &velocity 0, &position, initial speed, &xz) (matrix
 * (the game's instructions are left out here)
 *     0xCDE60 does just that) and hands it to the life spawn manager, which calls Spawn vtbl+0x10 = 0xD0680 ->
 *     0xCFC00 once the model is in: Create at the matrix's position (road 0, ground 1, keep 1; if that fails traffic
 *     removes one ambient car, 0x4D8E0(1), and it tries again), the car's paint, the life lists (0xCE070),
 * (the game's instructions are left out here)
 *     vtbl+0x14 = 0xD06B0 -> 0xCFE00 (unregisters it all, VS->vtbl+4); release vtbl+0x18 = 0xCEFB0 (the life manager
 *     deletes the vehicle later, 0xB98B0). [car+0x9C] is the car's controller: 1 for the player's car.
 *   - The model must be resident: a mission vehicle asks the spooler [0x339A38] for it (0xC3E10:
 *     0x1B4A40(0, model, &xz, 1)) and spawns once "CanSpawn" 0xCEF60 holds: [0x339C10]->0x229020(model) == 0 and
 *     [0x339A38]->0x1B3200(0, model) == 1. The request is dropped with 0x1B4A60 (same arguments).
 *
 * dpl_spawn_vehicle(c, model, pos, heading): while the model is not resident (dpl_spawn_wait = 1, the default) it makes
 * the spooler request and returns 0 (pending: call it again on a later frame); once resident it makes the car and
 * returns 1 (dpl_spawn_last = the car). dpl_spawn_mission = 1 (default): as a mission's vehicle, on the ground at pos
 * (the player can get in); 0: the bare Create (road dpl_spawn_road, ground dpl_spawn_ground) with the mission's
 * registration in [0x339AC4] (the player can't get in), evicting one traffic car and retrying once when it fails
 * (dpl_spawn_evict). -1: refused (bad model, no level yet, or no car could be made). dpl_spawn_wait = 0 makes the car
 * at once (the game may substitute a resident model). While a car is pending, one spooler request is kept (the last
 * model asked for), dropped when another model is asked for or by dpl_spawn_release.
 * Model holds (r238 freeze fix): every car made here keeps its model requested for as long as it is alive - one
 * request per model (refcounted here), made when the first car of the model is made (the pending request becomes
 * it), dropped when the last one is despawned or found gone (another call of this file sees it out of the vehicle
 * list: the game removed it, or a level change). The game's own rule: a vehicle's actor keeps its model requested
 * while it lives (0xC3C90 swaps the request with the model, the release drops it) - this file makes its cars without
 * an actor. The spooler's drop 0x1B4500 removes the request record and releases the model when no other record holds
 * it; it never asks the vehicle system, so a model released with its cars alive can be unloaded and its memory
 * reused: their node arrays [car+0x44] point into the model's data, and the per-car visual update 0x218FF0 loops for
 * ever on a node that does not advance (r238 on the device: a HOTROD made, then an ALBION asked for - the HOTROD's
 * request dropped while the HOTROD lived, the game thread spinning at the visual update's esp).
 * dpl_spawn_ahead(c, model, dist): the same, dist ahead of view 3's camera (the free camera when it is on), facing its
 * direction; with dpl_spawn_ground_ray (default) on the ground under that point, else at the camera's height.
 * Enterability (devtools_enter, devtools_enter2): Triangle on foot (Character_GetIntoAVehicle, the player
 * controller's action +0x8C, 0xF2583) finds its car with 0xB4270, which asks only the vehicle finder [0x339AC0]
 * (0x1937E0, the nearest of: traffic's cars, the enterable list [0x339BB0], [0x3399B4]'s) and then enters it through
 * char vtbl+0xAC. A life vehicle's car is in [0x339BB0] only while lv+0x2E0 is set: the vehicle actor sets it after
 * the spawn (0xC3E10: the parameters' vtbl+0xC(!locked) = 0xD0620, which adds or removes (car, vehicle)), the
 * vehicle's despawn (0xD06B0) takes the car out again. Without it (r265) the car is never found
 * (dpl_spawn_enterable). (The search 0x143290 -> 0x18DA60 lists a mission-way car too, but Triangle does not use it:
 * it serves the weapon/lock-on action +0x15C.) Also, each behind a switch for the device's A/B: the height (a car
 * left in the air under a high camera) and the vehicle actor's setup (dpl_spawn_actor_setup: among others the car's
 * controller [car+0x9C] 4 as the game's script vehicles have, not 8; 0xB4270 adds a test for 8).
 * dpl_spawn_life_of(car): the life vehicle of a mission-way car this file made (0 otherwise).
 * dpl_despawn_vehicle(c, car): for a car this file made that is still in the vehicle list; refused (-1) for the car the
 * player sits in ([car+0x9C] == 1). A mission-style car goes through the vehicle's despawn and release (refused when
 * its vehicle is no longer a life vehicle owning that car: a level change in between), a bare one through a
 * mission's despawn ([0x3399B4]->vtbl+0x24, [0x339AC4]->0x194F10, VS->vtbl+4). A level load frees the cars made
 * here; calling dpl_spawn_reset then (recommended, not required) forgets them at once.
 * Call these on the game thread at a frame boundary, outside the traversal (the port's frame start), with the
 * context the frame runs on: they push their frames below esp and leave esp and every register as they found them. */
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "xv_x86rt.h"
#include "xv_recomp_protos.h"
#define DPL_GUEST_LOCALS
#include "dpl_guest.h"

/* the game's functions through the dispatcher (no link dependency on their lifted bodies, no new roots) */
void xv_call(xctx *c, uint32_t target);

int dpl_spawn_mission = 1;     /* 1: as a mission's vehicle (the player can get in); 0: the bare Create */
int dpl_spawn_wait = 1;        /* 1: wait (pending, 0) until the model is resident, as a mission does; 0: create now */
int dpl_spawn_road = 0;        /* bare Create only: 1 onto the nearest road, in its direction; 0 at the point */
int dpl_spawn_ground = 1;      /* bare Create only: 1 on the ground below the point; 0 at the given height */
int dpl_spawn_evict = 1;       /* bare Create only: no room -> traffic removes one ambient car, then one retry */
int dpl_spawn_ground_ray = 1;  /* dpl_spawn_ahead: 1 the point dropped to the ground under the camera (a long ray down,
                                * the world's collision as Create's ground test uses it; the character's height when
                                * nothing is hit); 0 the camera's height (r238: Create's own 6 m ray missed the ground
                                * under a high camera and left the car in the air) */
float dpl_spawn_ground_y;      /* statistics: dpl_spawn_ahead's last spawn height (with dpl_spawn_ground_ray) */
uint32_t dpl_spawn_actor_setup = 1;   /* mission way: 1 the vehicle actor's setter calls (0xC4880) on the new vehicle
                                       * before its Spawn, with the actor's defaults; 0 without them (r238) */
uint32_t dpl_spawn_enterable = 1;     /* mission way: 1 the vehicle actor's "enterable" call after the Spawn (0xC3E94:
                                       * the parameters' vtbl+0xC(1) = 0xD0620: lv+0x2E0 = 1 and (car, vehicle) added
                                       * to the enterable list [0x339BB0], the only place Triangle's finder 0xB4270
                                       * looks for a car that is not traffic); 0 without it (r265: never found) */
uint32_t dpl_spawn_listed;     /* statistics: 1 when the last car made is in the enterable list [0x339BB0] */
uint32_t dpl_spawn_last;       /* the last car made (guest address), 0 none */
uint32_t dpl_spawns, dpl_despawns;   /* statistics */
uint32_t dpl_spawn_holds;      /* statistics: the models held now (a car of each made here and alive) */
uint32_t dpl_spawn_hold_adds, dpl_spawn_hold_drops;   /* statistics: holds made / dropped (spooler requests) */

#define SPAWN_MODELS_MAX 96u   /* Vehicles\Vehicles.txt on the retail disc */
#define SPAWN_TRACK 16u
#define SPAWN_HOLD_MODELS 0x100u   /* model ids (model_count() is at most 0xC8) */
static uint32_t spawned[SPAWN_TRACK];              /* the cars made here and not despawned (for dpl_despawn_vehicle) */
static uint32_t spawned_vs[SPAWN_TRACK];           /* the vehicle system they were made in (a new level makes a new one) */
static uint32_t spawned_lv[SPAWN_TRACK];           /* their life vehicle (mission-style), 0 for a bare one */
static uint32_t spawned_model[SPAWN_TRACK];        /* the model each one holds (hold_n) */
static uint8_t hold_n[SPAWN_HOLD_MODELS];          /* cars made here and alive, per model */
static uint32_t hold_xz[SPAWN_HOLD_MODELS][2];     /* the request's point (the drop must name the same request) */
static uint32_t hold_spool[SPAWN_HOLD_MODELS];     /* the spooler it was made in ([0x339A38]) */
static uint32_t req_model = 0xFFFFFFFFu;           /* the outstanding spooler request */
static uint32_t req_xz[2];
static uint32_t req_spool;                         /* the spooler it was made in */
static uint32_t req_calls;                         /* pending answers since the request */
int dpl_spawn_rerequest = 600;   /* pending answers after which the request is made again (a level load in between
                                  * drops the spooler's requests; the port need not tell this file, see dpl_spawn_reset) */

/* forget the request, the cars made and their holds without dropping anything (a level change: the port may call it,
 * it is not required - a level load drops the spooler's requests; without it the next call of this file finds the
 * cars gone and drops their holds, a no-op on a spooler that no longer has them) */
void dpl_spawn_reset(void)
{
    req_model = 0xFFFFFFFFu; req_calls = 0; dpl_spawn_last = 0;
    memset(spawned, 0, sizeof spawned); memset(spawned_vs, 0, sizeof spawned_vs); memset(spawned_lv, 0, sizeof spawned_lv);
    memset(spawned_model, 0, sizeof spawned_model); memset(hold_n, 0, sizeof hold_n); dpl_spawn_holds = 0;
}

static inline uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

/* the number of vehicle types: the game's table when it is loaded, else the disc's */
static uint32_t model_count(xctx *c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t n = X_IMG32(0x0032D67Cu);
    return X_IMG32(0x0032D680u) && n && n <= 0xC8u ? n : SPAWN_MODELS_MAX;
}

/* scratch below esp: `bytes` of data at the returned address, esp left under it (callers restore esp) */
static uint32_t scratch(xctx *c, uint32_t bytes)
{
    const uint32_t a = (c->r[4] - bytes - 0x10u) & ~0xFu;
    c->r[4] = a;
    return a;
}

/* [0x339C10]->0x229020(model): 1 = not usable from the database (reserved, or no config) */
static int vs_unusable(xctx *c, uint32_t model)
{
    DPL_LOCAL_BASES(c);
    X_PUSH32(model); X_PUSH32(0x000CEF7Du);
    c->r[1] = X_IMG32(0x00339C10u);
    xv_call(c, 0x00229020u);
    return (c->r[0] & 0xFFu) != 0;
}

/* [0x339A38]->0x1B3200(0, model): 1 = resident */
static int spool_resident(xctx *c, uint32_t model)
{
    DPL_LOCAL_BASES(c);
    X_PUSH32(model & 0xFFFFu); X_PUSH32(0u); X_PUSH32(0x000CEF98u);
    c->r[1] = X_IMG32(0x00339A38u);
    xv_call(c, 0x001B3200u);
    return (c->r[0] & 0xFFu) == 1u;
}

/* [0x339A38]->0x1B4A40 / 0x1B4A60(0, model, &xz, 1): ask for / drop a model (the vehicle actor's 0xC3E10 / 0xC3C90) */
static void spool_request(xctx *c, uint32_t fn, uint32_t model, const uint32_t xz[2])
{
    DPL_LOCAL_BASES(c);
    const uint32_t sp = c->r[4], b = scratch(c, 8u);
    DPL_SW32(b) = xz[0]; DPL_SW32(b + 4u) = xz[1];
    X_PUSH32(1u); X_PUSH32(b); X_PUSH32(model & 0xFFFFu); X_PUSH32(0u); X_PUSH32(0x000C3E3Du);
    c->r[1] = X_IMG32(0x00339A38u);
    xv_call(c, fn);
    c->r[4] = sp;
}

/* a car of `model` made: the first one takes the model's hold - the pending request when it was for this model (it
 * becomes the hold, nothing asked again), else a new request at xz (a model that was resident without one of ours:
 * whoever requested it may drop it later) */
static void hold_add(xctx *c, uint32_t model, const uint32_t xz[2])
{
    DPL_LOCAL_BASES(c);
    if (model >= SPAWN_HOLD_MODELS || hold_n[model]++) return;
    if (req_model == model && req_spool == X_IMG32(0x00339A38u)) {
        hold_xz[model][0] = req_xz[0]; hold_xz[model][1] = req_xz[1];
        req_model = 0xFFFFFFFFu; req_calls = 0;
    } else {
        if (req_model == model) { req_model = 0xFFFFFFFFu; req_calls = 0; }   /* made in another spooler: gone with it */
        hold_xz[model][0] = xz[0]; hold_xz[model][1] = xz[1];
        spool_request(c, 0x001B4A40u, model, hold_xz[model]);
    }
    hold_spool[model] = X_IMG32(0x00339A38u);
    ++dpl_spawn_holds; ++dpl_spawn_hold_adds;
}

/* a car of `model` despawned or gone: the last one drops the model's request (in the spooler that has it) */
static void hold_drop(xctx *c, uint32_t model)
{
    DPL_LOCAL_BASES(c);
    if (model >= SPAWN_HOLD_MODELS || !hold_n[model] || --hold_n[model]) return;
    --dpl_spawn_holds; ++dpl_spawn_hold_drops;
    if (X_IMG32(0x00339A38u) && X_IMG32(0x00339A38u) == hold_spool[model])
        spool_request(c, 0x001B4A60u, model, hold_xz[model]);
}

/* VS->Create (vtable +0xC = 0x22A4B0): the car or 0 */
static uint32_t vs_create(xctx *c, uint32_t model, const float pos[3], float heading)
{
    DPL_LOCAL_BASES(c);
    const uint32_t sp = c->r[4], out = scratch(c, 4u), vs = X_IMG32(0x00339C10u) - 4u;
    DPL_SW32(out) = 0u;
    X_PUSH32(1u);                                  /* keep */
    X_PUSH32(dpl_spawn_ground ? 1u : 0u);          /* ground */
    X_PUSH32(dpl_spawn_road ? 1u : 0u);            /* road */
    X_PUSH32(f2u(heading));
    X_PUSH32(f2u(1.0f)); X_PUSH32(f2u(pos[2])); X_PUSH32(f2u(pos[1])); X_PUSH32(f2u(pos[0]));
    X_PUSH32(model); X_PUSH32(out); X_PUSH32(0x000CF11Fu);
    c->r[1] = vs;
    xv_call(c, X_M32(X_M32(vs) + 0x0Cu));
    const uint32_t car = DPL_SM32(out);
    c->r[4] = sp;
    return car;
}

/* a life vehicle's virtual call without stack arguments (vtbl+off) */
static void lv_call0(xctx *c, uint32_t lv, uint32_t off, uint32_t ret)
{
    DPL_LOCAL_BASES(c);
    X_PUSH32(ret);
    c->r[1] = lv;
    xv_call(c, X_M32(X_M32(lv) + off));
}

 
static void obj_call1(xctx *c, uint32_t obj, uint32_t off, uint32_t arg, uint32_t ret)
{
    DPL_LOCAL_BASES(c);
    X_PUSH32(arg); X_PUSH32(ret);
    c->r[1] = obj;
    xv_call(c, X_M32(X_M32(obj) + off));
}

/* dpl_spawn_actor_setup: what the vehicle actor (vtable 0x2EB950, its vehicle create 0xC4880) does to its new life
 * vehicle after the init (vtbl+0x34) and before the spawn, with the values its script loader 0xC4550 leaves when the
 * script gives none ("Impact Softness" 1, "Explosion Softness" 1, "Impact Fragility" 1, "Tint Value" -1, "Flags" 1;
 * +0xB0 is 1 after every load):
 *   the damage parameters, the sub-object lv+0x24 (vtable 0x2EC9E4): +0x18 impact 1.0, +0x1C explosion 1.0, +0x20
 *     bullet (no default in the loader: the vehicle's own value is kept), +0x24 fragility 1.0, +0x28 tint -1, +0x2C 0;
 *   vtbl+0x5C(1): lv+0x246 = 1 (the init leaves 0);
 *   vtbl+0x4C(4): lv+0x248 = 4 - the init leaves 8; the spawn (0xCE070) gives the car this controller ([car+0x9C]):
 *     4 is what a car the player got out of has, 8 a stopped AI car (every r238 spawned car was 8);
 *   vtbl+0x60(1): lv+0x2A1 = 1 (Flags bit 21 clear; the init already sets 1);
 *   the parameters' +0x30(0) (Flags bit 18 clear).
 * Not done: vtbl+0x7C (lv+0x2A2 = 1, "this vehicle owns the model request": 0xCFBA0 would then drop a request named by
 * lv+0x27C / lv+0x260 - the same as this file's model hold, which must stay this file's); vtbl+0x24 (lv+0x5C = the
 * owning script's id, word [owner+0x4C]: there is no owner) and the sub-object lv+0x44's +8 (lv+0x298 / +0x29C, the
 * script's two identifiers: none); vtbl+0x44(0, 0) (no effect); the initial speed (0). The return addresses are the
 * actor's call sites. */
static void actor_setup(xctx *c, uint32_t lv)
{
    DPL_LOCAL_BASES(c);
    const uint32_t prm = lv + 0x24u;
    obj_call1(c, prm, 0x18u, f2u(1.0f), 0x000C4952u);                 /* Impact Softness */
    obj_call1(c, prm, 0x1Cu, f2u(1.0f), 0x000C4968u);                 /* Explosion Softness */
    obj_call1(c, prm, 0x20u, X_M32(prm + 0x214u), 0x000C497Eu);       /* Bullet Softness: the vehicle's own */
    obj_call1(c, prm, 0x24u, f2u(1.0f), 0x000C4994u);                 /* Impact Fragility */
    obj_call1(c, prm, 0x28u, 0xFFFFFFFFu, 0x000C49AAu);               /* Tint Value: none */
    obj_call1(c, prm, 0x2Cu, 0u, 0x000C49BBu);
    obj_call1(c, lv, 0x5Cu, 1u, 0x000C49CFu);                         /* lv+0x246 = 1 */
    obj_call1(c, lv, 0x4Cu, 4u, 0x000C49EFu);                         /* lv+0x248 = 4: the car's controller */
    obj_call1(c, lv, 0x60u, 1u, 0x000C4A22u);                         /* lv+0x2A1 = 1 */
    obj_call1(c, prm, 0x30u, 0u, 0x000C4A40u);
}

/* the ground under (x, z) from the height top: the world's collision ray 0x13880 (ecx [0x3268A0], edx the ray: flags
 * (the game's instructions are left out here)
 * 0x18) - Create's ground test (0x22A6D5..0x22A7AD, from 1 above the point, 6 long) with a long ray. 1 and *y the
 * ground's height (result +0 == 2: hit, +4 the distance), 0 nothing hit. */
static int ground_below(xctx *c, float x, float top, float z, float len, float *y)
{
    DPL_LOCAL_BASES(c);
    if (!X_IMG32(0x003268A0u)) return 0;
    const uint32_t sp = c->r[4], ray = scratch(c, 0x80u), res = ray + 0x30u;
    DPL_SW32(ray) = 0u;
    DPL_SW32(ray + 0x04u) = f2u(x); DPL_SW32(ray + 0x08u) = f2u(top); DPL_SW32(ray + 0x0Cu) = f2u(z);
    DPL_SW32(ray + 0x10u) = f2u(1.0f);
    DPL_SW32(ray + 0x14u) = 0u; DPL_SW32(ray + 0x18u) = f2u(-1.0f); DPL_SW32(ray + 0x1Cu) = 0u; DPL_SW32(ray + 0x20u) = 0u;
    DPL_SW32(ray + 0x24u) = f2u(len);
    DPL_SW32(ray + 0x28u) = 0x20u;
    for (uint32_t i = 0; i < 0x40u; i += 4u) DPL_SW32(res + i) = 0u;
    X_PUSH32(4u); X_PUSH32(0u); X_PUSH32(0u); X_PUSH32(0u); X_PUSH32(1u); X_PUSH32(res); X_PUSH32(0x0022A7A6u);
    c->r[1] = X_IMG32(0x003268A0u); c->r[2] = ray;
    xv_call(c, 0x00013880u);
    const int hit = DPL_SM32(res) == 2u;
    if (hit) *y = top - X_MF32(res + 4u);
    c->r[4] = sp;
    return hit;
}

/* as a mission's vehicle (the vehicle actor's 0xC4880, then the spawn manager's Spawn): the car, *lvp its vehicle */
static uint32_t mission_create(xctx *c, uint32_t model, const float pos[3], float heading, uint32_t *lvp)
{
    DPL_LOCAL_BASES(c);
    *lvp = 0;
    const uint32_t ctxp = X_IMG32(0x0033999Cu);
    if (!ctxp) return 0;
    X_PUSH32(0x000C4892u);                         /* CreateObject(0x87): the vehicle + 4 */
    c->r[1] = 0x87u;
    xv_call(c, 0x001CAF80u);
    if (!c->r[0]) return 0;
    const uint32_t lv = c->r[0] - 4u;
    const uint32_t sp = c->r[4], b = scratch(c, 0x80u);
    const float s = sinf(heading), co = cosf(heading);
    const float m[16] = { co, 0.0f, -s, 0.0f,  0.0f, 1.0f, 0.0f, 0.0f,  s, 0.0f, co, 0.0f,  pos[0], pos[1], pos[2], 1.0f };
    for (uint32_t i = 0; i < 16u; ++i) DPL_SW32(b + 4u * i) = f2u(m[i]);          /* b+0x00: the matrix */
    const uint32_t p4 = b + 0x40u, z4 = b + 0x50u, xz = b + 0x60u, out = b + 0x68u;
    DPL_SW32(p4) = f2u(pos[0]); DPL_SW32(p4 + 4u) = f2u(pos[1]); DPL_SW32(p4 + 8u) = f2u(pos[2]); DPL_SW32(p4 + 12u) = f2u(1.0f);
    for (uint32_t i = 0; i < 4u; ++i) DPL_SW32(z4 + 4u * i) = 0u;
    DPL_SW32(xz) = f2u(pos[0]); DPL_SW32(xz + 4u) = f2u(pos[2]);
    DPL_SW32(out) = 0u;
    X_PUSH32(xz); X_PUSH32(0u); X_PUSH32(p4); X_PUSH32(z4); X_PUSH32(p4);       /* &xz, speed 0, &pos, &velocity, &pos */
    X_PUSH32(X_M32(ctxp + 4u)); X_PUSH32(model); X_PUSH32(b); X_PUSH32(out);    /* context, model, &matrix, &out */
    X_PUSH32(0x000C493Cu);
    c->r[1] = lv;
    xv_call(c, X_M32(X_M32(lv) + 0x34u));        /* init 0xCECD0 (ret 0x24) */
    c->r[4] = sp;
    if (dpl_spawn_actor_setup) actor_setup(c, lv);   /* the vehicle actor's setters (the car's controller 4) */
    lv_call0(c, lv, 0x40u, 0x000CEEC6u);          /* create mode 0 (0xCDE60) */
    lv_call0(c, lv, 0x10u, 0x000D068Fu);          /* Spawn 0xD0680 -> 0xCFC00 */
    const uint32_t car = X_M32(lv + 0x74u);
    if (!car) { lv_call0(c, lv, 0x18u, 0x000C4509u); return 0; }   /* nothing made: release the vehicle */
    if (dpl_spawn_enterable) obj_call1(c, lv + 0x24u, 0x0Cu, 1u, 0x000C3E97u);   /* enterable (0xD0620) */
    *lvp = lv;
    return car;
}

/* is car in the enterable list [0x339BB0] (vtable 0x2F0CFC: up to 32 (car, data) nodes, the list head +0x210, the
 * first node [+0x214], a node's next +4, its car +8)? */
static uint32_t enterable_listed(xctx *c, uint32_t car)
{
    DPL_LOCAL_BASES(c);
    const uint32_t l = X_IMG32(0x00339BB0u);
    if (!l || !car) return 0;
    const uint32_t head = l + 0x210u;
    uint32_t n = X_M32(l + 0x214u);
    for (uint32_t k = 0; n != head && n && k < 64u; ++k, n = X_M32(n + 4u))
        if (X_M32(n + 8u) == car) return 1;
    return 0;
}

/* 0x4D8E0(cl = 1): traffic removes one ambient car (when [0x31E059] allows) */
static void traffic_evict(xctx *c)
{
    DPL_LOCAL_BASES(c);
    X_PUSH32(0x000CFC3Au);
    c->r[1] = 1u;
    xv_call(c, 0x0004D8E0u);
}

/* [0x339AC4]->0x194C90 / 0x194F10(&{2, car + 4}): register / unregister (a mission car's 0xCFD3F / 0xCFE57) */
static void reg_pair(xctx *c, uint32_t fn, uint32_t car)
{
    DPL_LOCAL_BASES(c);
    const uint32_t sp = c->r[4], b = scratch(c, 8u);
    DPL_SW32(b) = 2u; DPL_SW32(b + 4u) = car + 4u;
    X_PUSH32(b); X_PUSH32(0x000CFD44u);
    c->r[1] = X_IMG32(0x00339AC4u);
    xv_call(c, fn);
    c->r[4] = sp;
}

static int in_list(xctx *c, uint32_t car)
{
    DPL_LOCAL_BASES(c);
    const uint32_t vs = X_IMG32(0x00339C10u) - 4u, n = X_M32(vs + 0x190u);
    for (uint32_t i = 0; i < n && i < 32u; ++i)
        if (X_M32(vs + 0x10u + 12u * i) == car) return 1;
    return 0;
}

/* slot i's car despawned or gone: forgotten, its model's hold dropped (registers kept) */
static void forget(xctx *c, uint32_t i)
{
    uint32_t keep[8];
    memcpy(keep, c->r, sizeof keep);
    hold_drop(c, spawned_model[i]);
    memcpy(c->r, keep, sizeof keep);
    if (dpl_spawn_last == spawned[i]) dpl_spawn_last = 0;
    spawned[i] = 0; spawned_lv[i] = 0;
}

/* the cars made here that are gone (the game removed them, or a level change): forgotten, their holds dropped */
static void sweep(xctx *c)
{
    DPL_LOCAL_BASES(c);
    const uint32_t vsp = X_IMG32(0x00339C10u);
    for (uint32_t i = 0; i < SPAWN_TRACK; ++i)
        if (spawned[i] && !(vsp && vsp == spawned_vs[i] && in_list(c, spawned[i]))) forget(c, i);
}

/* the life vehicle of a car this file made the mission way (its base: CreateObject(0x87) - 4, the entry in the mission
 * list [0x339BD0]+0x84 and the enter search's type-0xA object; [lv+0x74] is the car); 0 for a bare car, a car not
 * made here or no longer tracked. No game calls: a plain read of this file's table (for the port's logs) */
uint32_t dpl_spawn_life_of(uint32_t car)
{
    if (!car) return 0;
    for (uint32_t i = 0; i < SPAWN_TRACK; ++i)
        if (spawned[i] == car) return spawned_lv[i];
    return 0;
}

void dpl_spawn_release(xctx *c)
{
    if (req_model == 0xFFFFFFFFu || !c) return;
    DPL_LOCAL_BASES(c);
    if (!X_IMG32(0x00339A38u)) { req_model = 0xFFFFFFFFu; return; }
    uint32_t keep[8];
    memcpy(keep, c->r, sizeof keep);
    spool_request(c, 0x001B4A60u, req_model, req_xz);
    memcpy(c->r, keep, sizeof keep);
    req_model = 0xFFFFFFFFu;
}

int dpl_spawn_vehicle(xctx *c, uint32_t model, const float pos[3], float heading)
{
    DPL_LOCAL_BASES(c);
    if (!pos || model >= model_count(c)) return -1;
    if (!X_IMG32(0x00339C10u) || !X_IMG32(0x00339A38u) || !X_IMG32(0x00339C04u) || !X_IMG32(0x00339AC4u)) return -1;
    if (dpl_spawn_mission && (!X_IMG32(0x00339BD0u) || !X_IMG32(0x0033999Cu))) return -1;
    uint32_t keep[8];
    memcpy(keep, c->r, sizeof keep);
    int ret = -1;
    sweep(c);
    const int ready = !vs_unusable(c, model) && spool_resident(c, model);
    if (!ready && dpl_spawn_wait) {
        if (req_model != model || ++req_calls > (uint32_t)dpl_spawn_rerequest) {
            /* ask the spooler for it (once; again after dpl_spawn_rerequest answers), drop the previous pending
             * request - never a hold (hold_add takes a made model's request over); a model a car made here holds is
             * requested already */
            if (req_model != 0xFFFFFFFFu) spool_request(c, 0x001B4A60u, req_model, req_xz);
            req_model = 0xFFFFFFFFu; req_calls = 0;
            if (!hold_n[model]) {
                req_xz[0] = f2u(pos[0]); req_xz[1] = f2u(pos[2]);
                spool_request(c, 0x001B4A40u, model, req_xz);
                req_model = model; req_spool = X_IMG32(0x00339A38u);
            }
        }
        ret = 0;
    } else {
        uint32_t lv = 0, car;
        if (dpl_spawn_mission) car = mission_create(c, model, pos, heading, &lv);   /* (its Spawn evicts and retries) */
        else {
            car = vs_create(c, model, pos, heading);
            if (!car && dpl_spawn_evict) { traffic_evict(c); car = vs_create(c, model, pos, heading); }
            if (car) reg_pair(c, 0x00194C90u, car);
        }
        if (car) {
            dpl_spawn_last = car; ++dpl_spawns;
            dpl_spawn_listed = enterable_listed(c, car);
            /* tracked cars hold their model (an untracked one - all SPAWN_TRACK slots taken - does not; with
             * dpl_spawn_wait = 0 a substituted model is not the one held) */
            const uint32_t xz[2] = { f2u(pos[0]), f2u(pos[2]) };
            for (uint32_t i = 0; i < SPAWN_TRACK; ++i)
                if (!spawned[i]) {
                    spawned[i] = car; spawned_vs[i] = X_IMG32(0x00339C10u); spawned_lv[i] = lv; spawned_model[i] = model;
                    hold_add(c, model, xz);
                    break;
                }
            ret = 1;
        }
    }
    memcpy(c->r, keep, sizeof keep);
    return ret;
}

int dpl_spawn_ahead(xctx *c, uint32_t model, float dist)
{
    DPL_LOCAL_BASES(c);
    const uint32_t view = X_IMG32(0x0039FC34u + 0x44u + 12u);   /* the renderer's view 3 = its slot object + 0x80 */
    if (!view) return -1;
    const uint32_t cam = view - 0x80u + 0x1E0u;                 /* rows +0 / +0x10 / +0x20, position +0x30 */
    float fx = -X_MF32(cam + 0x20u), fz = -X_MF32(cam + 0x28u);  /* the view looks along -row 2 */
    const float l = sqrtf(fx * fx + fz * fz);
    if (!(l > 1e-4f)) { fx = 0.0f; fz = 1.0f; } else { fx /= l; fz /= l; }
    float pos[3] = { X_MF32(cam + 0x30u) + fx * dist, X_MF32(cam + 0x34u), X_MF32(cam + 0x38u) + fz * dist };
    if (dpl_spawn_ground_ray) {
        /* the ground under the point (a ray from 2 above the camera's height, 300 long), the point 0.5 above it so
         * Create's own ground test (1 above, 6 long) lands the car there; nothing hit: the player's character's
         * height + 1 (pm [0x339BA8] -> +0x1C actor -> +0x564 handle -> +0x58 character, +0x40 position) */
        uint32_t keep[8];
        memcpy(keep, c->r, sizeof keep);
        float gy;
        if (ground_below(c, pos[0], pos[1] + 2.0f, pos[2], 300.0f, &gy)) pos[1] = gy + 0.5f;
        else {
            const uint32_t pm = X_IMG32(0x00339BA8u), actor = pm ? X_M32(pm + 0x1Cu) : 0u;
            const uint32_t h = actor ? X_M32(actor + 0x564u) : 0u, ch = h ? X_M32(h + 0x58u) : 0u;
            if (ch) pos[1] = X_MF32(ch + 0x44u) + 1.0f;
        }
        memcpy(c->r, keep, sizeof keep);
        dpl_spawn_ground_y = pos[1];
    }
    return dpl_spawn_vehicle(c, model, pos, atan2f(fx, fz));
}

int dpl_despawn_vehicle(xctx *c, uint32_t car)
{
    DPL_LOCAL_BASES(c);
    uint32_t i = 0;
    while (i < SPAWN_TRACK && (!car || spawned[i] != car)) ++i;
    if (i == SPAWN_TRACK) return -1;
    if (!X_IMG32(0x00339C10u) || X_IMG32(0x00339C10u) != spawned_vs[i] || !in_list(c, car)) {
        forget(c, i); return -1;                                 /* gone already: its hold dropped */
    }
    if (X_M32(car + 0x9Cu) == 1u) return -1;                   /* the player's car: keep it (and keep tracking it) */
    if (!X_IMG32(0x00339AC4u) || !X_IMG32(0x003399B4u)) return -1;
    const uint32_t lv = spawned_lv[i];
    if (lv && (X_M32(lv) != 0x002ECA80u || X_M32(lv + 0x74u) != car)) {   /* not our vehicle any more (a level change) */
        return -1;                       /* the car is still in the list: kept tracked, its hold dropped once it leaves */
    }
    uint32_t keep[8];
    memcpy(keep, c->r, sizeof keep);
    if (lv) {                                                    /* the vehicle's despawn (0xD06B0 -> 0xCFE00), release */
        lv_call0(c, lv, 0x14u, 0x000C4504u);
        lv_call0(c, lv, 0x18u, 0x000C4509u);
    } else {                                                     /* a mission's despawn of a bare car */
        const uint32_t sp = c->r[4], slot = scratch(c, 4u);
        const uint32_t m = X_IMG32(0x003399B4u), vs = X_IMG32(0x00339C10u) - 4u;
        X_PUSH32(car); X_PUSH32(0x000CFE25u);                    /* [0x3399B4]->vtbl+0x24(car) */
        c->r[1] = m;
        xv_call(c, X_M32(X_M32(m) + 0x24u));
        reg_pair(c, 0x00194F10u, car);
        DPL_SW32(slot) = car;                                    /* VS->vtbl+4(&car) */
        X_PUSH32(slot); X_PUSH32(0x000CFF32u);
        c->r[1] = vs;
        xv_call(c, X_M32(X_M32(vs) + 0x04u));
        c->r[4] = sp;
    }
    memcpy(c->r, keep, sizeof keep);
    const int gone = !in_list(c, car);
    if (gone) { forget(c, i); ++dpl_despawns; }                  /* its model's hold dropped with it */
    return gone ? 1 : -1;
}
