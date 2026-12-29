/* Game state for the test bot (--bot-state / --bot-input, port/tools/bot.py).
 *
 * Compiled with the game's flags and headers (port/CMakeLists.txt, unit
 * vs_port_game), so it reads the real structures, not hand-copied offsets.
 * Read-only: it never changes game state.
 *
 * The battle program's globals only mean something once it is loaded
 * (main.c sets inGame), and actor pointers are followed only if they point
 * into emulated PS1 RAM, so stale or garbage values cannot crash the game.
 */
#include "common.h"
#include "src/BATTLE/BATTLE.PRG/146C.h"
#include "src/BATTLE/BATTLE.PRG/30DB0.h"
#include "src/BATTLE/BATTLE.PRG/5BF94.h"
#include "src/BATTLE/BATTLE.PRG/57B1C.h"
#include "src/SLUS_010.40/gameFlags.h"
#include "src/SLUS_010.40/gameState.h"
#include "src/SLUS_010.40/actions.h"
#include "src/SLUS_010.40/inventory.h"

extern vs_Container* vs_menuD_containerData; /* MENUD 234.c */
#include "pc_platform.h"
#include "pc_pad.h"

#include <stdio.h>

void func_80086754(int, vs_ActorStats*); /* 146C.c: remove statuses */
#include <string.h>

extern int inGame;          /* main.c: 1 once the battle program runs */
extern u_int D_800F196C;    /* 146C.c: field/battle UI state (5 = menu open) */
extern int D_800F55F8;      /* 5BF94.c: effect particles in use */
extern int D_800F55F0;      /* 5BF94.c: particle pool size */
short getEventState(void);  /* 4DEA8.c: 4 while event scripts run */
int vs_battle_getSavePointId(void);     /* 146C.c: save point id under Ashley, 0 = none */
MpdTile* getRoomTile(u_int x, u_int z, int surface); /* 146C.c */

/* vs_battle_getSavePointId dereferences the tile under Ashley without a check: the
   game only calls it while that tile exists, but during a room change
   Ashley's tile already belongs to the next room (seen entering zone 12
   from 9/17: segfault). Look the tile up the same way first. */
static int save_point_id(void)
{
    vs_ActorPosition p;
    u_int flags = vs_battle_getActorFlags(0);
    MpdTile* tile;

    vs_battle_getActorPosition(0, &p);
    if (flags & 0x70000) {
        tile = getRoomTile(0, 0, (flags & 0x70000) >> 16);
    } else {
        tile = getRoomTile(p.unk0.unk0.x, p.unk0.unk0.z, p.unk0.unk0.surface);
    }
    return tile != NULL ? vs_battle_getSavePointId() : 0;
}

/* Emulated PS1 RAM (pc_platform.h): heap objects live here. */
#define RAM_START 0x80000000u
#define RAM_END   0x80400000u

int pc_chain_state(int (*valid)(const void*, unsigned long), int* out); /* 146C.c */
int pc_menu_cursor(void); /* MAINMENU 58EC.c */
extern int savePointData[48];               /* MENU0 84.c: teleport destinations */
extern u_char vs_main_locationZoneMapIds[]; /* SLUS zones.h */
int pc_ability_first(void); /* MENU2 64.c */
extern void* mpdTriggerSection; /* 4DEA8.c: the room's event triggers */
static int in_ram(const void* p, unsigned long size)
{
    unsigned long a = (unsigned long)p;
    return a >= RAM_START && a < RAM_END && size <= RAM_END - a;
}

/* Appends to buf; returns the new length (never past cap). */
static int put(char* buf, int len, int cap, const char* text)
{
    while (*text != '\0' && len < cap - 1) {
        buf[len++] = *text++;
    }
    buf[len] = '\0';
    return len;
}

/* Appends "[classes 0-5],[affinities 0-6]]" of a blade: class points
 * (Human, Beast, Undead, Phantom, Dragon, Evil) and affinity points
 * (Physical, Air, Fire, Earth, Water, Light, Dark), which grow with use
 * and add to the damage against that class or element. */
static int put_points(char* buf, int len, int cap, const signed char* classes,
    const signed char* affinities)
{
    char item[96];
    snprintf(item, sizeof item, "[%d,%d,%d,%d,%d,%d],[%d,%d,%d,%d,%d,%d,%d]]", classes[0],
        classes[1], classes[2], classes[3], classes[4], classes[5], affinities[0], affinities[1],
        affinities[2], affinities[3], affinities[4], affinities[5], affinities[6]);
    return put(buf, len, cap, item);
}

/* Floor height at the centre of a tile, as getTerrainHeight (146C.c) reads
 * it through func_80099514 (2EA3C.c): world units, negative is up;
 * -32768 off the map. */
static int tile_height_layer(MpdRoomCollisionMapSection* map, int x, int z, int layer)
{
    short* cells = (short*)(map + 1) + layer * map->unk6; /* 2EA3C.c func_80099514 */
    signed char* blocks = (signed char*)(map + 1) + map->unk6 * 4;
    short cell = cells[z * map->width + x];
    int sub = blocks[(cell & 0x7FF) * 16 + 2 * 4 + 2]; /* sub-cell (2,2): the centre */
    int v = (sub + ((cell & 0xF800) >> 9)) & 0x7F;
    return (short)(((map->unk4 - v * 2) * 8) & 0x7FFF) | (sub & 0x80 ? 0x8000 : 0);
}

static int tile_height(MpdRoomCollisionMapSection* map, int x, int z)
{
    return tile_height_layer(map, x, z, 0);
}

/* The second layer's height at a tile's centre, signed (negative is up),
 * or 1 for none (146C.c func_8008DDA8: a positive height means none). */
static int tile_height2(MpdRoomCollisionMapSection* map, int x, int z)
{
    short* cells = (short*)(map + 1) + map->unk6;
    signed char* blocks = (signed char*)(map + 1) + map->unk6 * 4;
    short cell = cells[z * map->width + x];
    int sub = blocks[(cell & 0x7FF) * 16 + 2 * 4 + 2];
    int h = (map->unk4 - ((sub + ((cell & 0xF800) >> 9)) & 0x7F) * 2) * 8;
    return h > 0 ? 1 : h;
}

/* Doors, chests and (when it changed) the tile map of the current room. */
static int room_state(char* buf, int len, int cap)
{
    /* What the bot was sent is host state: after a save state loads, send
     * the map again. */
    static PC_HOST unsigned long lastSum = 1; /* checksum of the last map sent */
    MpdRoomSection* r = &vs_battle_roomData;
    char item[96];
    int i, n;

    len = put(buf, len, cap, ",\"doors\":[");
    if (in_ram(r->doorSection, r->header.doorSectionLen)) {
        n = r->header.doorSectionLen / 12;
        for (i = 0; i < n; ++i) {
            vs_Warp* w = &r->doorSection[i];
            int locked = ((u_char*)&vs_main_stateFlags)[w->unlockFlag] < w->unlockValue;
            snprintf(item, sizeof item, "%s[%d,%d,%d,%d,%d,%d,%d,%d]", i ? "," : "",
                w->triggerTile.x, w->triggerTile.z, w->triggerTile.surface, w->zndId, w->mpdId,
                locked, w->unlockFlag, w->unlockValue);
            len = put(buf, len, cap, item);
        }
    }
    len = put(buf, len, cap, "],\"lockdoors\":[");
    if (in_ram(r->sectionA, r->header.sectionALen)) {
        n = r->header.sectionALen / sizeof *r->sectionA;
        for (i = 0; i < n; ++i) {
            MpdRoomSectionA* d = &r->sectionA[i];
            snprintf(item, sizeof item, "%s[%d,%d,%d,%d,%d,%d]", i ? "," : "", d->unk0.unk0,
                d->unk0.unk2, d->unk0.unk8.lock.state, d->keyOrSigil, d->unkE, d->unk12);
            len = put(buf, len, cap, item);
        }
    }
    len = put(buf, len, cap, "],\"chests\":[");
    if (in_ram(r->section13, r->header.section13Len)) {
        n = r->header.section13Len / sizeof *r->section13;
        for (i = 0; i < n; ++i) {
            MpdRoomSection13* c = &r->section13[i];
            int opened = ((u_char*)&vs_main_stateFlags)[c->unk10 + 0x3C0] != 0;
            snprintf(item, sizeof item, "%s[%d,%d,%d,%d,%d,%d,%d,%d,%d,%d]", i ? "," : "",
                c->unk0, c->unk2, c->unk4, c->unk6, c->unk8, c->unk10, c->unk12, opened,
                c->unkC, c->unkE);
            len = put(buf, len, cap, item);
        }
    }
    len = put(buf, len, cap, "],\"cloudstones\":[");
    if (in_ram(r->cloudstoneSection, r->header.cloudstoneSectionLen)) {
        n = r->header.cloudstoneSectionLen / sizeof *r->cloudstoneSection;
        for (i = 0; i < n; ++i) {
            MpdCloudstone* c = &r->cloudstoneSection[i];
            int k;
            snprintf(item, sizeof item, "%s[%d,%d,%d,%d,%d,%d,%d,%d,[", i ? "," : "",
                c->x >> 12, c->y >> 12, c->z >> 12, c->docked, c->toWaypoint, c->rider,
                c->needsRider, c->stopped);
            len = put(buf, len, cap, item);
            for (k = 0; k < 4; ++k) {
                snprintf(item, sizeof item, "%s[%d,%d,%d,%d]", k ? "," : "",
                    (int)c->waypoints[k].vx, (int)c->waypoints[k].vy, (int)c->waypoints[k].vz,
                    (int)c->waypoints[k].pad);
                len = put(buf, len, cap, item);
            }
            len = put(buf, len, cap, "]]");
        }
    }
    len = put(buf, len, cap, "]");

    if (in_ram(r->collisionMapSection, sizeof *r->collisionMapSection)) {
        int w = r->collisionMapSection->width, h = r->collisionMapSection->height;
        unsigned long sum = (unsigned long)w * 131 + h + vs_battle_spawnPoint.zndId * 7919u
                          + vs_battle_spawnPoint.mpdId * 104729u;
        if (w <= 0 || h <= 0 || w > 64 || h > 64 || !in_ram(r->tileMap, w * h * 4)) {
            return len;
        }
        for (i = 0; i < w * h; ++i) {
            sum = sum * 31 + r->tileMap[i].shape * 32 + r->tileMap[i].unk0_0;
            /* Heights too: room events can raise or lower floors (the
             * Chamber of Fear earthquake) without changing the tiles. */
            sum = sum * 31 + (unsigned)tile_height(r->collisionMapSection, i % w, i / w);
        }
        if (sum != lastSum && cap - len > w * h * 16 + 64) {
            lastSum = sum;
            snprintf(item, sizeof item, ",\"map\":{\"w\":%d,\"h\":%d,\"tiles\":\"", w, h);
            len = put(buf, len, cap, item);
            for (i = 0; i < w * h; ++i) {
                buf[len++] = (char)('0' + r->tileMap[i].shape);
                buf[len++] = (char)('A' + r->tileMap[i].unk0_0);
            }
            buf[len] = '\0';
            len = put(buf, len, cap, "\",\"heights\":[");
            for (i = 0; i < w * h; ++i) {
                snprintf(item, sizeof item, "%s%d", i ? "," : "",
                    tile_height(r->collisionMapSection, i % w, i / w));
                len = put(buf, len, cap, item);
            }
            /* The second layer (146C.c func_8008DDA8: positive = none): a
             * floor under a bridge or a tunnel's roof (53/31). */
            len = put(buf, len, cap, "],\"heights2\":[");
            for (i = 0; i < w * h; ++i) {
                snprintf(item, sizeof item, "%s%d", i ? "," : "",
                    tile_height2(r->collisionMapSection, i % w, i / w));
                len = put(buf, len, cap, item);
            }
            len = put(buf, len, cap, "]}");
            if (getenv("BOT_TRIGGERS") != NULL && mpdTriggerSection != NULL) {
                /* Debug: the room's event triggers (4DEA8.c requestEvent):
                 * kind mask, event id, then conditions, raw. */
                int t, k;
                for (t = 0; t < 16; ++t) {
                    unsigned short off = ((unsigned short*)mpdTriggerSection)[t];
                    unsigned char* d;
                    char line[200];
                    int n;
                    if (off == 0xFFFF) {
                        break;
                    }
                    d = (unsigned char*)mpdTriggerSection + off;
                    n = snprintf(line, sizeof line, "TRIG %d:", t);
                    for (k = 0; k < 40 && n < (int)sizeof line - 4; ++k) {
                        n += snprintf(line + n, sizeof line - n, " %02x", d[k]);
                    }
                    pc_log("%s", line);
                }
            }
            if (getenv("BOT_SUBCELLS") != NULL) {
                /* Debug: the 4x4 sub-cell heights of each layer-0 tile, to
                 * stderr (a puzzle's steps and holes, 24/12). */
                MpdRoomCollisionMapSection* m = r->collisionMapSection;
                short* cells = (short*)(m + 1);
                signed char* blocks = (signed char*)(m + 1) + m->unk6 * 4;
                int k;
                for (i = 0; i < w * h; ++i) {
                    short cell = cells[i];
                    char line[160];
                    int n = snprintf(line, sizeof line, "SUB %d %d", i % w, i / w);
                    for (k = 0; k < 16; ++k) {
                        int sub = blocks[(cell & 0x7FF) * 16 + k];
                        int v = (sub + ((cell & 0xF800) >> 9)) & 0x7F;
                        n += snprintf(line + n, sizeof line - n, " %d",
                            (short)((((m->unk4 - v * 2) * 8) & 0x7FFF) << 1) >> 1);
                    }
                    pc_log("%s", line);
                }
            }
        }
    }
    return len;
}

/* One JSON object describing what the bot needs:
 *   in_game   1 when the battle program (field and combat) is running
 *   learned   unlocked action ids (spells, chain/defense abilities 0x16-0x35,
 *             break arts 0xB8+); chain_map / defense_map: the ability ids on
 *             Circle, Triangle, Square (vs_main_settings)
 *   chain     [hits so far, ability timer, target window, input attempted,
 *             input successful, previous button, acting actor, its action
 *             type (actions.h: 1 spell, 2 ability)] of the
 *             current attack; acting actor 0 = Ashley's chain window, else
 *             the enemy whose hit Ashley may defend against (146C.c
 *             resolveBattleAbilityTiming: a mapped button counts when the timer is past
 *             the window by at most a margin of 2-14)
 *   keys      buttons held on the keyboard/gamepad (PC_BTN_* bits), so a
 *             recorder can log a person's play
 *   event     event script state (4 = a cutscene/script is running)
 *   hp, mp    Ashley's [current, max]
 *   equip     [shield id, accessory id, [armor id per limb x6]] (0 = none;
 *             limbs in vs_ActorStats order)
 *   pos       Ashley's world position [x, y, z]
 *   drawn     1 when Ashley's weapon is drawn (battle mode)
 *   facing    Ashley's facing angle (0-4095; 38C1C.c func_800A38E0 turns
 *             it into the tile in front)
 *   carrying  1 while Ashley holds a crate
 *   speed     [walk, run] speeds (stats unk31/unk33; legs down or Numbness
 *             halve them; a run under 18 makes every jump the short one)
 *   anim      Ashley's animation id (71-84, or carrying: 146C.c makes a jump
 *             the short walking one)
 *   cam       the camera [yaw, pitch, distance]
 *             (vs_battle_cameraCurrentSpherical.values)
 *   room      [zone, room] most recently entered (vs_battle_spawnPoint)
 *   ui        the battle loop's UI state (146C.c D_800F196C; 1 = free
 *             control, 5 = a menu is open)
 *   delay     Ashley's action delay (menus and attacks wait for 0)
 *   particles [in use, pool size] of the effect particle pool
 *   menu      submenu open in the main menu (vs_battle_menuState.currentMenu:
 *             7 = Data; 0x3F = none)
 *   save_tiles the room's save points [[x, z, surface, id], ...] (section 9)
 *   save_points the teleport list: [[id, state, zone, room], ...]
 *   save_point id of the save point Ashley stands on (0 = none; only
 *             read with free control, when the room is loaded)
 *   enemies   [[slot, hp, maxHp, x, y, z, role], ...] for enemy actors
 *   names     [[slot, name], ...] the enemy actors' names (ASCII)
 *   items     [[id, count], ...] misc (consumable) items carried
 *   misc_list [cursor row, [id, ...]] while an item list is open: the misc
 *             items in list order (only meaningful for the MISC list)
 *   transfer_cat storage container category tab (0-6 weapons .. misc, 7 the
 *             transfer list), only while the container menu is open
 *   store_weapons the container's weapons (REMOVE list order), with it:
 *             [position, index, blade id, category, material, STR, damage
 *             type, DP, max DP, [classes], [affinities]]
 *   (blades entries end with [classes 0-5], [affinities 0-6]: Human, Beast,
 *             Undead, Phantom, Dragon, Evil; Physical, Air, Fire, Earth,
 *             Water, Light, Dark points, which grow with use)
 *   rows      [[id, y, highlighted, x, state], ...] menu rows on screen
 *             (state 5 dismissed/flying out, x 320 off screen; the COMMAND
 *             menu is rows 2-9; highlighted marks its cursor)
 *   effect    id of the last action effect requested (D_800F5230.effectId:
 *             attacks, techniques and spells of anyone in the fight)
 *   actors    [[slot, id, subType, role, tile x, tile z, x, y, z, object type, moves left (objects)], ...]
 *             of every actor (Ashley, enemies, and objects such as crates:
 *             object = the cube type, D_800F45E0[slot]->unk16C.actorId; -1
 *             for actors with a model)
 *   doors     [[tile x, tile z, surface, to zone, to room, locked, flag,
 *             value], ...] of the room (locked: story flag `flag` (a byte of
 *             vs_main_stateFlags) is below `value`,
 *             as checked by 146C.c when Ashley steps on it)
 *             (vs_battle_roomData.doorSection; a door is taken by walking
 *             onto its tile)
 *   chests    [[tile x, tile z, surface, unk6, unk8, flag, side, opened, lock,
 *             key],
 *             ...] (section13; 146C.c func_80074950: Cross opens one when
 *             Ashley faces it from side `side` (a facing quadrant) and its
 *             flag (+0x3C0) is still 0; opened = that flag is set; lock:
 *             1 key `key`, 2 a magic seal, 3 locked (146C.c func_800743E0's
 *             message; the Unlock spell clears 2 and 3: func_8006CE70))
 *   lockdoors [[tile x, tile z, lock state, key or sigil item, unkE, unk12],
 *             ...]: door objects (lock state 1 or 3: locked; Cross handles a
 *             door only while unkE and unk12 are 0: 146C.c func_80073AFC)
 *   cloudstones [[x, y, z, docked, toWaypoint, rider, needsRider, stopped,
 *             [[wx, wy, wz, wait], x4]], ...]: moving platforms (world units;
 *             waypoints raw)
 *   flags     vs_main_stateFlags as hex, only when a flag changed
 *   map       only when the room or its tiles changed: {"w":W,"h":H,
 *             "tiles":"..."}, two characters per tile, row by row (z then
 *             x): the shape (0 = full floor, 1-4 = triangles, 5 = blocked)
 *             and the 5-bit type field (unk0_0) as a letter 'A' + value;
 *             "heights": floor height at each tile's centre (negative is
 *             up; the 0x8000 bit marks special floor)
 * Returns the length written to buf. */
/* The story state flags (vs_main_stateFlags) as hex, when they changed. */
static int flags_state(char* buf, int len, int cap)
{
    static PC_HOST unsigned char last[sizeof vs_main_stateFlags];
    static PC_HOST int sent;
    const unsigned char* f = (const unsigned char*)&vs_main_stateFlags;
    int i;

    if (sent && memcmp(last, f, sizeof last) == 0) {
        return len;
    }
    if (cap - len < (int)sizeof last * 2 + 16) {
        return len;
    }
    memcpy(last, f, sizeof last);
    sent = 1;
    len = put(buf, len, cap, ",\"flags\":\"");
    for (i = 0; i < (int)sizeof last; ++i) {
        snprintf(buf + len, cap - len, "%02x", f[i]);
        len += 2;
    }
    return put(buf, len, cap, "\"");
}

/* QA only (--qa-arts-ready): keep the kill count of the equipped weapon
 * type one below its next break art, so the next kill that counts (146C.c
 * func_80085390: a normal attack, chain ability or art as the killing
 * blow, flag 0x82 >= 10) teaches that art. Lets a test reach every art
 * level without hundreds of kills; the emulator bridge does the same.
 * PC_HOST: an option of this run, not restored by a save state. */
PC_HOST int pc_qa_arts_ready;

static void qa_arts_ready(int cat)
{
    int got = vs_main_artsStatus.artsLearned[cat];
    if (got < 4) {
        u_short want = vs_main_artsPointsRequirements[cat][got] - 1;
        if (vs_main_artsStatus.kills.weaponCategories[cat] < want) {
            vs_main_artsStatus.kills.weaponCategories[cat] = want;
        }
    }
}

/* QA only (--qa-hp N): Ashley's max and current HP become N whenever max
 * HP is not N (once, and again if the game reloads his stats) or his HP
 * falls below N / 4 (long fights: no death; hits up to 3N/4 are measured
 * whole), so the
 * whole damage of an attack that would kill him can be measured (the 17/0
 * dragon's breath took all of 258 HP at once). The bridge does the same.
 * PC_HOST: from a state saved without it, --qa-hp was lost on load.
 * Body parts are refilled too (below half their max: legs at a third
 * slowed Ashley's run-up and 53/21's leap fell short, god31).
 * --qa-hp-room Z/R: only in that room; on leaving it his real max HP comes
 * back (current HP capped to it), so the rest of the run is fair. */
/* QA only (--qa-learn LIST, a cheat code to test faster): the action ids
 * in LIST ("22-53,96" or "all") are learned, as when the game teaches them
 * (146C.c setActionUnlocked, MENU2 143C.c breakArtUnlocked): unlocked bit,
 * the saved bitmap vs_main_actionsLearned (INITBTL 18.c reads it back),
 * and for a break art (184 + 4 * (weapon category - 1) + level) the
 * category's arts count. "all" = Ashley's abilities (22-53, type 2),
 * spells (54-140, type 1: 141+ are enemy abilities) and break arts
 * (184-223, type 3). --qa-dump-actions prints id, type and name
 * of all 256 actions once in game (to pick lists). PC_HOST: run options. */
PC_HOST char pc_qa_learn_ids[256];
PC_HOST int pc_qa_learn_all, pc_qa_dump_actions;

void pc_qa_learn_parse(const char* list)
{
    while (*list) {
        int a, b, n = 0;
        if (strncmp(list, "all", 3) == 0) {
            pc_qa_learn_all = 1;
            list += 3;
        } else if (sscanf(list, "%d-%d%n", &a, &b, &n) == 2 && n > 0) {
            for (; a <= b; ++a) {
                if (a > 0 && a < 256) {
                    pc_qa_learn_ids[a] = 1;
                }
            }
            list += n;
        } else if (sscanf(list, "%d%n", &a, &n) == 1 && n > 0) {
            if (a > 0 && a < 256) {
                pc_qa_learn_ids[a] = 1;
            }
            list += n;
        } else {
            ++list;
        }
        if (*list == ',') {
            ++list;
        }
    }
}

static void qa_learn(void)
{
    int i;
    for (i = 1; i < 256; ++i) {
        int art = i >= 184 && i < 224;
        int want = pc_qa_learn_ids[i]
                || (pc_qa_learn_all && (art || (i < 141 && (vs_main_actions[i].type == 1
                                                             || vs_main_actions[i].type == 2))));
        if (!want) {
            continue;
        }
        vs_main_actions[i].unlocked = 1;
        vs_main_actionsLearned[i >> 3] |= 0x80 >> (i & 7);
        if (art) {
            int cat = ((i - 184) / 4 + 1) % 10, level = (i - 184) % 4 + 1;
            if (vs_main_artsStatus.artsLearned[cat] < level) {
                vs_main_artsStatus.artsLearned[cat] = level;
            }
        }
    }
}

/* QA only (--qa-mp N, a cheat to test every spell): Ashley's max and
 * current MP become N whenever max MP is not N or MP falls below N / 2.
 * The bridge does the same. PC_HOST: a run option. */
PC_HOST int pc_qa_mp;
PC_HOST int pc_qa_one_hit;
PC_HOST int pc_qa_hp;
PC_HOST int pc_qa_hp_zone = -1, pc_qa_hp_room = -1;
static int qa_hp_real; /* max HP before --qa-hp-room changed it, 0 = untouched */
int pc_loot_list(int* out, int max, int* cursor); /* src/MENU/MENUB.PRG/260.c */

int pc_bot_state(char* buf, int cap, long frame)
{
    char item[160];
    int len, i, first = 1;
    Actor* ashley;
    D_800F4538_t* model;

    if (cap < 64) {
        return 0;
    }
    snprintf(item, sizeof item, "{\"frame\":%ld,\"in_game\":%d,\"keys\":%u", frame, inGame,
             (unsigned)pc_pad_host_buttons());
    len = put(buf, 0, cap, item);
    if (!inGame) {
        return put(buf, len, cap, "}");
    }
    snprintf(item, sizeof item, ",\"event\":%d,\"ui\":%u,\"room\":[%d,%d],\"particles\":[%d,%d],\"menu\":%d,\"effect\":%d",
        getEventState(), D_800F196C, vs_battle_spawnPoint.zndId, vs_battle_spawnPoint.mpdId,
        D_800F55F8, D_800F55F0, vs_battle_menuState.currentMenu, D_800F5230.effectId);
    len = put(buf, len, cap, item);

    ashley = vs_battle_actors[0];
    if (pc_qa_dump_actions == 1 && in_ram(ashley, sizeof *ashley)) {
        for (i = 0; i < 256; ++i) {
            pc_log("action %d type %d unlocked %d cost %d %.24s", i,
                vs_main_actions[i].type, vs_main_actions[i].unlocked, vs_main_actions[i].cost,
                vs_main_actions[i].name);
        }
        pc_qa_dump_actions = 2;
    }
    if (in_ram(ashley, sizeof *ashley)) {
        qa_learn();
    }
    if (pc_qa_arts_ready && in_ram(ashley, sizeof *ashley)) {
        qa_arts_ready(ashley->equippedWeaponCategory % 10);
    }
    if (pc_qa_one_hit) {
        /* Enemies at 1 HP: any hit kills, through the game's own damage
         * and death code (drops, boss rewards and unlocks as usual). */
        for (i = 1; i < 16; ++i) {
            Actor* a = vs_battle_actors[i];
            if (in_ram(a, sizeof *a) && in_ram(a->stats, sizeof *a->stats)
                && (a->role & (actorRoleEngagedEnemy | actorRoleDisengagedEnemy))
                && a->stats->currentHP > 1) {
                a->stats->currentHP = 1;
            }
        }
    }
    if (pc_qa_mp > 0 && in_ram(ashley, sizeof *ashley) && in_ram(ashley->stats, sizeof *ashley->stats)
        && (ashley->stats->maxMP != pc_qa_mp || ashley->stats->currentMP < pc_qa_mp / 2)) {
        ashley->stats->maxMP = ashley->stats->currentMP = pc_qa_mp;
    }
    if (pc_qa_hp > 0 && in_ram(ashley, sizeof *ashley) && in_ram(ashley->stats, sizeof *ashley->stats)) {
        int here = pc_qa_hp_zone < 0 || (vs_battle_spawnPoint.zndId == pc_qa_hp_zone
                                            && vs_battle_spawnPoint.mpdId == pc_qa_hp_room);
        if (here && (ashley->stats->maxHP != pc_qa_hp || ashley->stats->currentHP < pc_qa_hp / 4)) {
            if (pc_qa_hp_zone >= 0 && qa_hp_real == 0) {
                qa_hp_real = ashley->stats->maxHP;
            } else if (qa_hp_real != 0 && ashley->stats->maxHP > pc_qa_hp) {
                /* The game raised max HP (a boss's reward): keep the gain. */
                qa_hp_real += ashley->stats->maxHP - pc_qa_hp;
            }
            ashley->stats->maxHP = ashley->stats->currentHP = pc_qa_hp;
        }
        if (here) {
            /* Body parts too: with only the total refilled, 50/19 left
             * Ashley with head, arms and legs down (statuses 0x17) for the
             * rest of the fight. Refill them and clear those bits
             * (actor.h vsBattleStatusHeadDown .. LegsDown). */
            int k, low = 0;
            for (k = 0; k < 6; ++k) {
                vs_UiEquipment_limb* l = &ashley->stats->limbs[k];
                low |= l->maxHp > 0 && l->hp < l->maxHp / 2;
            }
            if (low) {
                for (k = 0; k < 6; ++k) {
                    ashley->stats->limbs[k].hp = ashley->stats->limbs[k].maxHp;
                }
                /* Through the game's status removal (146C.c), which also
                 * gives back what a part being down took: legs down halves
                 * the run speed (stats unk31/unk33), and a bare bit clear
                 * left it halved for good. Every jump was then the short
                 * one (god31/god32: 53/21 and 53/28 fell short for a
                 * million frames). */
                func_80086754(ashley->stats->statuses & 0x1F, ashley->stats);
            }
        }
        if (!here && qa_hp_real != 0) {
            ashley->stats->maxHP = qa_hp_real;
            if (ashley->stats->currentHP > qa_hp_real) {
                ashley->stats->currentHP = qa_hp_real;
            }
            qa_hp_real = 0;
        }
    }
    if (D_800F196C == 1 && in_ram(ashley, sizeof *ashley)) {
        snprintf(item, sizeof item, ",\"save_point\":%d", save_point_id());
        len = put(buf, len, cap, item);
    }
    /* The teleport list (MENU0 15AC.c teleportMenu): the save points with a
     * state (1 usable, 2 shown disabled), in index order, as [id, state,
     * zone, room] (id = index + 1, as save_point; room from savePointData's
     * location id, 146C.c getLocationId's table). */
    len = put(buf, len, cap, ",\"save_points\":[");
    for (i = 0, first = 1; i < 48; ++i) {
        int st = vs_main_stateFlags.savePointStates[i], loc = savePointData[i] & 0xFFFF;
        if (st == 0 || loc == 0) {
            continue;
        }
        snprintf(item, sizeof item, "%s[%d,%d,%d,%d]", first ? "" : ",", i + 1, st,
            vs_main_locationZoneMapIds[loc * 2], vs_main_locationZoneMapIds[loc * 2 + 1]);
        len = put(buf, len, cap, item);
        first = 0;
    }
    len = put(buf, len, cap, "]");
    first = 1;
    /* The room's save points (vs_battle_getSavePointId: a section 9 entry with unk6
       16 on the tile; unkA = its id): [x, z, surface, id]. */
    {
        MpdRoomSection9* e = vs_battle_roomData.section9;
        int n9 = vs_battle_roomData.header.section9Len / sizeof *e, f9 = 1;
        if (n9 > 0 && n9 < 512 && in_ram(e, n9 * sizeof *e)) {
            len = put(buf, len, cap, ",\"save_tiles\":[");
            for (i = 0; i < n9; ++i, ++e) {
                if (e->unk6 == 16) {
                    snprintf(item, sizeof item, "%s[%d,%d,%d,%d]", f9 ? "" : ",",
                             e->unk0, e->unk2, e->unk4, e->unkA);
                    len = put(buf, len, cap, item);
                    f9 = 0;
                }
            }
            len = put(buf, len, cap, "]");
        }
    }
    if (in_ram(ashley, sizeof *ashley) && in_ram(ashley->stats, sizeof *ashley->stats)) {
        snprintf(item, sizeof item, ",\"hp\":[%d,%d],\"mp\":[%d,%d]", ashley->stats->currentHP,
            ashley->stats->maxHP, ashley->stats->currentMP, ashley->stats->maxMP);
        len = put(buf, len, cap, item);
        snprintf(item, sizeof item, ",\"delay\":%u,\"risk\":%u,\"status\":%d",
            ashley->stats->actionDelay, ashley->stats->risk, ashley->stats->statuses);
        len = put(buf, len, cap, item);
        {
            vs_ActorStats* st = ashley->stats;
            snprintf(item, sizeof item, ",\"equip\":[%d,%d,[%d,%d,%d,%d,%d,%d]]",
                st->shield.base.id, st->accessory.accessory.id, st->limbs[0].armor.armor.id,
                st->limbs[1].armor.armor.id, st->limbs[2].armor.armor.id,
                st->limbs[3].armor.armor.id, st->limbs[4].armor.armor.id,
                st->limbs[5].armor.armor.id);
            len = put(buf, len, cap, item);
        }
        {
            /* Learned actions (vs_main_actions[i].unlocked: spells, chain
             * and defense abilities 0x16-0x35, break arts 0xB8+) and the
             * chain/defense abilities mapped to the buttons. */
            int i, first = 1;
            len = put(buf, len, cap, ",\"learned\":[");
            for (i = 0; i < 256; ++i) {
                if (vs_main_actions[i].unlocked) {
                    snprintf(item, sizeof item, "%s%d", first ? "" : ",", i);
                    len = put(buf, len, cap, item);
                    first = 0;
                }
            }
            snprintf(item, sizeof item, "],\"chain_map\":[%d,%d,%d,%d],\"defense_map\":[%d,%d,%d,%d]",
                vs_main_settings.mappedChainAbilities[0], vs_main_settings.mappedChainAbilities[1],
                vs_main_settings.mappedChainAbilities[2], vs_main_settings.mappedChainAbilities[3],
                vs_main_settings.mappedDefenseAbilities[0],
                vs_main_settings.mappedDefenseAbilities[1],
                vs_main_settings.mappedDefenseAbilities[2],
                vs_main_settings.mappedDefenseAbilities[3]);
            len = put(buf, len, cap, item);
        }
        {
            /* Break arts of the equipped weapon's category (MENU2 143C.c
             * breakArtUnlocked): [category, arts learned, kills with the
             * category, kills needed for the next art (0: all learned),
             * total kills]. */
            int cat = ashley->equippedWeaponCategory % 10;
            int learned = vs_main_artsStatus.artsLearned[cat];
            snprintf(item, sizeof item, ",\"arts\":[%d,%d,%d,%d,%d]",
                ashley->equippedWeaponCategory, learned,
                vs_main_artsStatus.kills.weaponCategories[cat],
                learned < 4 ? vs_main_artsPointsRequirements[cat][learned] : 0,
                vs_main_artsStatus.kills.total);
            len = put(buf, len, cap, item);
        }
        {
            int c[8];
            if (pc_chain_state(in_ram, c)) {
                snprintf(item, sizeof item, ",\"chain\":[%d,%d,%d,%d,%d,%d,%d,%d]", c[0], c[1],
                    c[2], c[3], c[4], c[5], c[6], c[7]);
                len = put(buf, len, cap, item);
            }
        }
    }
    model = D_800F4538[0];
    if (in_ram(model, sizeof *model)) {
        snprintf(item, sizeof item,
            ",\"pos\":[%d,%d,%d],\"drawn\":%d,\"facing\":%d,\"carrying\":%d,\"anim\":%d",
            model->unk0.position.vx, model->unk0.position.vy, model->unk0.position.vz,
            model->unk0.weaponDrawn, model->unk0.facing & 0xFFF, model->unk5AC_3,
            model->animationId);
        len = put(buf, len, cap, item);
    }
    if (in_ram(ashley, sizeof *ashley) && in_ram(ashley->stats, sizeof *ashley->stats)) {
        snprintf(item, sizeof item, ",\"speed\":[%d,%d]", ashley->stats->unk31,
            ashley->stats->unk33);
        len = put(buf, len, cap, item);
    }
    snprintf(item, sizeof item, ",\"cam\":[%d,%d,%d]", vs_battle_cameraCurrentSpherical.values.yaw,
        vs_battle_cameraCurrentSpherical.values.pitch,
        vs_battle_cameraCurrentSpherical.values.distance);
    len = put(buf, len, cap, item);

    len = put(buf, len, cap, ",\"enemies\":[");
    for (i = 1; i < 16; ++i) {
        Actor* a = vs_battle_actors[i];
        D_800F4538_t* m = D_800F4538[i];
        if (!in_ram(a, sizeof *a) || !in_ram(a->stats, sizeof *a->stats)
            || !(a->role & (actorRoleEngagedEnemy | actorRoleDisengagedEnemy))) {
            continue;
        }
        if (in_ram(m, sizeof *m)) {
            snprintf(item, sizeof item, "%s[%d,%d,%d,%d,%d,%d,%d]", first ? "" : ",", i,
                a->stats->currentHP, a->stats->maxHP, m->unk0.position.vx,
                m->unk0.position.vy, m->unk0.position.vz, a->role);
        } else {
            snprintf(item, sizeof item, "%s[%d,%d,%d,null,null,null,%d]", first ? "" : ",", i,
                a->stats->currentHP, a->stats->maxHP, a->role);
        }
        len = put(buf, len, cap, item);
        first = 0;
    }
    /* Enemy names (ActorStats.name, game text: 0-9 A-Z a-z, 0x8F and
     * 0xF0+ codes as a space, 0xE7 the end; others as '?'): Sydney fights on Ashley's side at
     * 40/24 with the enemies' role. */
    len = put(buf, len, cap, "],\"names\":[");
    first = 1;
    for (i = 1; i < 16; ++i) {
        Actor* a = vs_battle_actors[i];
        char name[25];
        int j, k;
        if (!in_ram(a, sizeof *a) || !in_ram(a->stats, sizeof *a->stats)
            || !(a->role & (actorRoleEngagedEnemy | actorRoleDisengagedEnemy))) {
            continue;
        }
        for (j = k = 0; j < 24; ++j, ++k) {
            u_char c = (u_char)a->stats->name[j];
            if (c == 0xE7) {
                break;
            }
            if (c >= 0xF0) { /* a control code and its byte ("Dark Crusader": a spacing) */
                name[k] = ' ';
                ++j;
                continue;
            }
            name[k] = c < 10 ? '0' + c : c < 36 ? 'A' + c - 10 : c < 62 ? 'a' + c - 36
                    : c == 0x8F ? ' ' : c == 0x96 ? '\'' : c == 0xA7 ? '-' : '?';
        }
        name[k] = 0;
        snprintf(item, sizeof item, "%s[%d,\"%s\"]", first ? "" : ",", i, name);
        len = put(buf, len, cap, item);
        first = 0;
    }
    /* Hit roll inputs (146C.c doesAttackHit and its hit functions):
     * [slot, agility, risk, [[limb hp, agilityDefenseBonus, chainEvasion,
     * defense vs Blunt, Edged, Piercing (limb types[1..3], indexed by damage type)] x6],
     * statuses (actor.h bits), STR (the defending stat, 146C.c mediatingStat)],
     * slot 0 = Ashley. */
    len = put(buf, len, cap, "],\"evasion\":[");
    first = 1;
    for (i = 0; i < 16; ++i) {
        Actor* a = vs_battle_actors[i];
        int k;
        if (!in_ram(a, sizeof *a) || !in_ram(a->stats, sizeof *a->stats)
            || (i != 0 && !(a->role & (actorRoleEngagedEnemy | actorRoleDisengagedEnemy)))) {
            continue;
        }
        snprintf(item, sizeof item, "%s[%d,%d,%d,[", first ? "" : ",", i, a->stats->agility,
            a->stats->risk);
        len = put(buf, len, cap, item);
        for (k = 0; k < 6; ++k) {
            snprintf(item, sizeof item, "%s[%d,%d,%d,%d,%d,%d]", k ? "," : "",
                a->stats->limbs[k].hp, a->stats->limbs[k].agilityDefenseBonus,
                a->stats->limbs[k].chainEvasion, a->stats->limbs[k].types[1],
                a->stats->limbs[k].types[2], a->stats->limbs[k].types[3]);
            len = put(buf, len, cap, item);
        }
        /* ... statuses, STR, class (0 Human 1 Beast 2 Undead 3 Phantom 4
         * Dragon 5 Evil; 7399C.c: Heal, action 96, hurts Undead). */
        snprintf(item, sizeof item, "],%d,%d,%d]", a->stats->statuses, a->stats->strength,
            a->stats->enemyClass);
        len = put(buf, len, cap, item);
        first = 0;
    }
    /* The target sphere's list (146C.c D_800F19CC_t, defined in that file:
     * read by its field offsets): [chosen, [[actor, limb, hit %] ...], cursor].
     * actor | 0x20 = an object (crate). cursor (unk298D, moved by
     * func_800C58F8) is the live pick, copied to chosen (unk298C) on
     * confirm; 0xFF = none. */
    {
        extern char* D_800F19CC;
        char* t = D_800F19CC;
        if (in_ram(t, 0x2C02)) {
            int n = *(u_short*)(t + 0x2C00);
            int k;
            snprintf(item, sizeof item, "],\"sphere\":[%d,[", *(u_char*)(t + 0x298C));
            len = put(buf, len, cap, item);
            for (k = 0; k < n && k < 23; ++k) {
                D_800F19CC_t5* e = (D_800F19CC_t5*)(t + 0x29C0) + k;
                snprintf(item, sizeof item, "%s[%d,%d,%d]", k ? "," : "", e->unk9, e->unkA,
                    e->unkE);
                len = put(buf, len, cap, item);
            }
            snprintf(item, sizeof item, "],%d", *(u_char*)(t + 0x298D));
            len = put(buf, len, cap, item);
        }
    }
    len = put(buf, len, cap, "],\"actors\":[");
    first = 1;
    for (i = 0; i < 16; ++i) {
        Actor* a = vs_battle_actors[i];
        D_800F4538_t* m = D_800F4538[i];
        if (!in_ram(a, sizeof *a)) {
            continue;
        }
        if (in_ram(m, sizeof *m)) {
            snprintf(item, sizeof item, "%s[%d,%d,%d,%d,%d,%d,%d,%d,%d,-1]", first ? "" : ",",
                i, a->id, a->subType, a->role, a->currentTile.x, a->currentTile.z,
                m->unk0.position.vx, m->unk0.position.vy, m->unk0.position.vz);
        } else if (in_ram(D_800F45E0[i], sizeof *D_800F45E0[i])) {
            /* An object (crate, cube): position in its own record; its
             * type; for a numbered rolling cube (type 1) the moves left
             * (44F14.c: --unk16C.unk1 per roll, fixed at 0). */
            D_800F45E0_t* o = D_800F45E0[i];
            snprintf(item, sizeof item, "%s[%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d]", first ? "" : ",",
                i, a->id, a->subType, a->role, o->unk0.currentTile.x, o->unk0.currentTile.z,
                o->unk0.position.vx, o->unk0.position.vy, o->unk0.position.vz,
                o->unk16C.actorId, o->unk16C.unk1);
        } else {
            snprintf(item, sizeof item, "%s[%d,%d,%d,%d,%d,%d,null,null,null,-1]",
                first ? "" : ",", i, a->id, a->subType, a->role, a->currentTile.x,
                a->currentTile.z);
        }
        len = put(buf, len, cap, item);
        first = 0;
    }
    len = put(buf, len, cap, "]");
    len = room_state(buf, len, cap);
    /* Assembled weapons in the order the menus list them
     * (vs_main_inventoryIndices.weapons: 1-based slots; MENUC 168.c):
     * [blade id, blade category, grip id, equipped] (inventory.h;
     * blade/grip are 1-based inventory indices). */
    len = put(buf, len, cap, ",\"weapons\":[");
    first = 1;
    for (i = 0; i < (int)(sizeof vs_main_inventoryIndices.weapons / sizeof vs_main_inventoryIndices.weapons[0]); ++i) {
        int slot = vs_main_inventoryIndices.weapons[i];
        vs_InventoryWeapon* w;
        vs_InventoryBlade* b;
        if (slot == 0 || slot > 8) {
            continue;
        }
        w = &vs_main_inventory.weapons[slot - 1];
        if (w->blade == 0 || w->blade > 16) {
            continue;
        }
        b = &vs_main_inventory.blades[w->blade - 1];
        snprintf(item, sizeof item, "%s[%d,%d,%d,%d]", first ? "" : ",", b->id, b->category,
            w->grip ? vs_main_inventory.grips[(w->grip - 1) & 15].id : 0, w->isEquipped);
        len = put(buf, len, cap, item);
        first = 0;
    }
    len = put(buf, len, cap, "]");
    /* Armour and shields in bag order (MENU3 16C.c equip lists: row 0 the
     * one worn on the slot, then the unworn ones of the slot's category in
     * this order): [inventory index, id, category, limb worn on (0 none,
     * 7 accessory), defense/STR, defense/INT, material, DP, max DP];
     * shields [index, id, equipped, STR, INT, material, DP, max DP]. Materials (workshops, MENUC
     * 168.c workshopMaterials bit numbers): 1 Wood, 2 Leather, 3 Bronze,
     * 4 Iron, 5 Hagane, 6 Silver, 7 Damascus. */
    len = put(buf, len, cap, ",\"armor\":[");
    first = 1;
    for (i = 0; i < 16; ++i) {
        int index = vs_main_inventoryIndices.armor[i];
        vs_InventoryArmor* a;
        if (index == 0 || index > 16) {
            continue;
        }
        a = &vs_main_inventory.armor[index - 1];
        snprintf(item, sizeof item, "%s[%d,%d,%d,%d,%d,%d,%d,%d,%d]", first ? "" : ",", index,
            a->id, a->category, a->limb, a->strength, a->intelligence, a->material,
            a->currentDp, a->maxDp);
        len = put(buf, len, cap, item);
        first = 0;
    }
    len = put(buf, len, cap, "],\"shields\":[");
    first = 1;
    for (i = 0; i < 8; ++i) {
        int index = vs_main_inventoryIndices.shields[i];
        vs_InventoryShield* sh;
        if (index == 0 || index > 8) {
            continue;
        }
        sh = &vs_main_inventory.shields[index - 1];
        snprintf(item, sizeof item, "%s[%d,%d,%d,%d,%d,%d,%d,%d]", first ? "" : ",", index,
            sh->base.id, sh->isEquipped, sh->base.strength, sh->base.intelligence,
            sh->base.material, sh->base.currentDp, sh->base.maxDp);
        len = put(buf, len, cap, item);
        first = 0;
    }
    len = put(buf, len, cap, "]");
    /* Every blade in bag order (loose and assembled; the combine lists):
     * [index, id, category, material, assembled weapon (0 loose), STR,
     * INT, AGI, max DP, max PP, damage type (1 Blunt, 2 Edged, 3 Piercing),
     * DP, PP]. Damage loses (maxDp - DP) * 100 / maxDp / 4 % (146C.c). */
    len = put(buf, len, cap, ",\"blades\":[");
    first = 1;
    for (i = 0; i < 16; ++i) {
        int index = vs_main_inventoryIndices.blades[i];
        vs_InventoryBlade* b;
        if (index == 0 || index > 16) {
            continue;
        }
        b = &vs_main_inventory.blades[index - 1];
        snprintf(item, sizeof item, "%s[%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,", first ? "" : ",",
            index, b->id, b->category, b->material, b->assembledWeaponIndex, b->strength,
            b->intelligence, b->agility, b->maxDp, b->maxPp, b->damageType, b->currentDp,
            b->currentPp);
        len = put(buf, len, cap, item);
        len = put_points(buf, len, cap, b->classes, b->affinities);
        first = 0;
    }
    len = put(buf, len, cap, "]");
    /* Every grip in bag order (the assemble lists): [index, id, category
     * (MENUC 168.c isValidGrip: 1 fits blade categories 1-3, 2 fits 4-7,
     * 3 fits 8, 4 fits 9), assembled weapon (0 loose), STR, INT, AGI]. */
    len = put(buf, len, cap, ",\"grips\":[");
    first = 1;
    for (i = 0; i < 16; ++i) {
        int index = vs_main_inventoryIndices.grips[i];
        vs_InventoryGrip* g;
        if (index == 0 || index > 16) {
            continue;
        }
        g = &vs_main_inventory.grips[index - 1];
        snprintf(item, sizeof item, "%s[%d,%d,%d,%d,%d,%d,%d]", first ? "" : ",", index, g->id,
            g->category, g->assembledWeaponIndex, g->strength, g->intelligence, g->agility);
        len = put(buf, len, cap, item);
        first = 0;
    }
    len = put(buf, len, cap, "]");
    if (in_ram(vs_battle_roomData.sectionB, sizeof *vs_battle_roomData.sectionB)
        && vs_battle_roomData.sectionB->isWorkshop) {
        /* MPD section B (mpd.h): 1 Work of Art ... (MENUC workshopMaterials) */
        snprintf(item, sizeof item, ",\"workshop\":%d", vs_battle_roomData.sectionB->isWorkshop);
        len = put(buf, len, cap, item);
    }
    if (vs_battle_menuState.currentMenu == 12) {
        /* The loot list (MENUB 260.c pc_loot_list): [category, taken,
         * fits, blade category or -1] per item, and the cursor. */
        int loot[4 * 32], cursor = 0, n = pc_loot_list(loot, 32, &cursor);
        len = put(buf, len, cap, ",\"loot\":[");
        for (i = 0; i < n; ++i) {
            snprintf(item, sizeof item, "%s[%d,%d,%d,%d]", i ? "," : "", loot[i * 4],
                loot[i * 4 + 1], loot[i * 4 + 2], loot[i * 4 + 3]);
            len = put(buf, len, cap, item);
        }
        snprintf(item, sizeof item, "],\"loot_cursor\":%d", cursor);
        len = put(buf, len, cap, item);
    }
    len = put(buf, len, cap, ",\"items\":[");
    first = 1;
    for (i = 0; i < (int)(sizeof vs_main_inventory.misc / sizeof vs_main_inventory.misc[0]); ++i) {
        vs_InventoryMisc* m = &vs_main_inventory.misc[i];
        if (m->id == 0 || m->count <= 0) {
            continue;
        }
        snprintf(item, sizeof item, "%s[%d,%d]", first ? "" : ",", m->id, m->count);
        len = put(buf, len, cap, item);
        first = 0;
    }
    len = put(buf, len, cap, "]");
    {
        /* While an item list is open: [cursor row, [misc ids in list order]]
         * (the list follows vs_main_inventoryIndices, not the inventory
         * slots, and remembers its cursor; MAINMENU C48.c). */
        int row = pc_menu_cursor();
        if ((vs_battle_menuState.currentMenu & 0x3F) == 3) {
            /* Menu 3 runs MENU2 (MAINMENU C48.c submenuEntrypoints: Battle
             * Abilities): the ability list scrolls; its first row on
             * screen, so row 20 + k is ability k + this. */
            snprintf(item, sizeof item, ",\"ability_first\":%d", pc_ability_first());
            len = put(buf, len, cap, item);
        }
        if (row >= 0) {
            snprintf(item, sizeof item, ",\"misc_list\":[%d,[", row);
            len = put(buf, len, cap, item);
            for (i = 0; i < 64 && vs_main_inventoryIndices.misc[i] != 0; ++i) {
                snprintf(item, sizeof item, "%s%d", i ? "," : "",
                    vs_main_inventory.misc[vs_main_inventoryIndices.misc[i] - 1].id);
                len = put(buf, len, cap, item);
            }
            len = put(buf, len, cap, "]]");
        }
    }
    if ((vs_battle_menuState.currentMenu & 0x3F) == 14) {
        /* Storage container (MENUD 234.c func_80107490): the category tab,
         * (menuCursorRow(vsSubmenuTransferCategory) - 1) & 7: 0-6 weapons,
         * blades, grips, shields, armor, gems, misc; 7 the transfer list.
         * vsSubmenuTransferCategory (MAINMENU 58EC.h) is 80. */
        snprintf(item, sizeof item, ",\"transfer_cat\":%d", (menuCursorRow(80) - 1) & 7);
        len = put(buf, len, cap, item);
        if (vs_menuD_containerData != NULL
            && in_ram(vs_menuD_containerData, sizeof *vs_menuD_containerData)) {
            /* What the container holds (MENUD 234.c vs_menuD_containerData,
             * read from the card's save): weapons in container order (the
             * REMOVE list), [position, index, blade id, category, material,
             * STR, damage type, DP, max DP, [classes], [affinities]]. */
            vs_Container* c = vs_menuD_containerData;
            len = put(buf, len, cap, ",\"store_weapons\":[");
            first = 1;
            for (i = 0; i < 32; ++i) {
                int index = c->indices.weapons[i];
                vs_InventoryWeapon* w;
                vs_InventoryBlade* b;
                if (index == 0 || index > 32) {
                    continue;
                }
                w = &c->data.weapons[index - 1];
                if (w->blade == 0 || w->blade > 64) {
                    continue;
                }
                b = &c->data.blades[w->blade - 1];
                snprintf(item, sizeof item, "%s[%d,%d,%d,%d,%d,%d,%d,%d,%d,", first ? "" : ",", i,
                    index, b->id, b->category, b->material, b->strength, b->damageType,
                    b->currentDp, b->maxDp);
                len = put(buf, len, cap, item);
                len = put_points(buf, len, cap, b->classes, b->affinities);
                first = 0;
            }
            len = put(buf, len, cap, "]");
        }
    }
    if (vs_battle_menuItems != NULL) {
        /* Menu rows on screen: [[id, y, highlighted, x, state], ...] (vs_battle_menuItems;
         * the COMMAND menu remembers its cursor: find it here). */
        len = put(buf, len, cap, ",\"rows\":[");
        first = 1;
        for (i = 0; i < 40; ++i) {
            vs_MenuItem* m = &vs_battle_menuItems[i];
            if (m->state == 0) {
                continue;
            }
            snprintf(item, sizeof item, "%s[%d,%d,%d,%d,%d]", first ? "" : ",", i, m->y,
                m->highlighted, m->x, m->state);
            len = put(buf, len, cap, item);
            first = 0;
        }
        len = put(buf, len, cap, "]");
    }
    len = flags_state(buf, len, cap);
    return put(buf, len, cap, "}");
}
