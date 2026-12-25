/* Structure layout for the emulator bridge (--emu-layout, port/tools/emu/).
 *
 * The test bot can also play the original game in PCSX-Redux, where a Lua
 * script reads the same values as bot_state.c straight from emulated RAM.
 * It needs the field offsets: this file prints them as JSON, computed from
 * the game's own headers (built like the game sources, so the layouts are
 * the ones the PC build uses; the PS1 layout is the same for these
 * structures: no 64-bit fields). Global addresses come from the PS1 ELFs
 * (bot.py). Each field is [offset, size, signed]; a 1-bit field is
 * [byte offset, bit mask].
 */
#include "common.h"
#include "src/BATTLE/BATTLE.PRG/146C.h"
#include "src/BATTLE/BATTLE.PRG/30DB0.h"
#include "src/BATTLE/BATTLE.PRG/5BF94.h"
#include "src/SLUS_010.40/gameFlags.h"
#include "src/SLUS_010.40/gameState.h"
#include "src/SLUS_010.40/actions.h"

void pc_chain_layout(unsigned* off); /* 146C.c */

#include <stdio.h>

/* The PsyQ headers replace the C library's: no offsetof, no stdout. */
#define OFFSET(type, member) ((unsigned)__builtin_offsetof(type, member))
#define FIELD(name, type, member)                                                           \
    len += snprintf(buf + len, cap - len, "%s\"%s\":[%u,%u,%d]", first ? "" : ",", name,     \
        OFFSET(type, member), (unsigned)sizeof(((type*)0)->member),                         \
        (__typeof__(((type*)0)->member))-1 < 0),                                            \
        first = 0

/* Any field, bitfield or not: [offset of its 32-bit word, shift, width],
 * found by setting it to all ones in a zeroed copy of its structure. */
static int bits(char* buf, int len, int cap, const char* name, const void* obj, unsigned size)
{
    const u_char* p = (const u_char*)obj;
    unsigned i, o, word, shift = 0, width = 0;

    for (i = 0; i < size && p[i] == 0; ++i) {
    }
    o = i & ~3u;
    word = p[o] | p[o + 1] << 8 | (o + 2 < size ? p[o + 2] << 16 : 0)
         | (o + 3 < size ? (unsigned)p[o + 3] << 24 : 0);
    while (shift < 32 && !(word >> shift & 1)) {
        ++shift;
    }
    while (shift + width < 32 && (word >> (shift + width) & 1)) {
        ++width;
    }
    return len + snprintf(buf + len, cap - len, ",\"%s\":[%u,%u,%u]", name, o, shift, width);
}
#define BITS(name, type, member)                                                         \
    do {                                                                                 \
        static type t_;                                                                  \
        t_.member = ~0u;                                                                 \
        len = bits(buf, len, cap, name, &t_, sizeof t_);                                 \
    } while (0)
#define SIZE(name, type) len += snprintf(buf + len, cap - len, ",\"%s\":%u", name, (unsigned)sizeof(type))

/* Writes the layout JSON (one line) into buf; returns its length. */
int pc_emu_layout(char* buf, int cap)
{
    static D_800F4538_t model; /* zeroed: used to find the bit of weaponDrawn */
    const u_char* bytes = (const u_char*)&model.unk0;
    int first = 1, len = 0;
    unsigned i;

    len += snprintf(buf + len, cap - len, "{");
    FIELD("actor.stats", Actor, stats);
    FIELD("actor.role", Actor, role);
    FIELD("actor.weaponCategory", Actor, equippedWeaponCategory);
    FIELD("arts.learned", vs_ArtsStatus, artsLearned[0]);
    FIELD("arts.kills", vs_ArtsStatus, kills.weaponCategories[0]);
    FIELD("arts.total", vs_ArtsStatus, kills.total);
    FIELD("stats.currentHP", vs_ActorStats, currentHP);
    FIELD("stats.maxHP", vs_ActorStats, maxHP);
    FIELD("stats.currentMP", vs_ActorStats, currentMP);
    FIELD("stats.maxMP", vs_ActorStats, maxMP);
    FIELD("stats.risk", vs_ActorStats, risk);
    FIELD("stats.statuses", vs_ActorStats, statuses);
    FIELD("stats.actionDelay", vs_ActorStats, actionDelay);
    FIELD("stats.shieldId", vs_ActorStats, shield.base.id);
    FIELD("stats.accessoryId", vs_ActorStats, accessory.accessory.id);
    FIELD("stats.limb0ArmorId", vs_ActorStats, limbs[0].armor.armor.id);
    len += snprintf(buf + len, cap - len, ",\"stats.limbSize\":%u",
        (unsigned)sizeof(((vs_ActorStats*)0)->limbs[0]));
    FIELD("model.x", D_800F4538_t, unk0.position.vx);
    FIELD("model.y", D_800F4538_t, unk0.position.vy);
    FIELD("model.z", D_800F4538_t, unk0.position.vz);
    FIELD("model.facing", D_800F4538_t, unk0.facing);
    BITS("model.carrying", D_800F4538_t, unk5AC_3);
    FIELD("spawn.zndId", __typeof__(vs_battle_spawnPoint), zndId);
    FIELD("spawn.mpdId", __typeof__(vs_battle_spawnPoint), mpdId);
    FIELD("menu.currentMenu", __typeof__(vs_battle_menuState), currentMenu);
    FIELD("effect.effectId", ActionEffectRequest, effectId);
    len += snprintf(buf + len, cap - len, ",\"inventory.misc\":[%u,%u]",
        OFFSET(__typeof__(vs_main_inventory), misc), (unsigned)sizeof vs_main_inventory.misc);
    len += snprintf(buf + len, cap - len, ",\"flags.size\":%u", (unsigned)sizeof vs_main_stateFlags);
    FIELD("indices.misc", vs_InventoryIndices, misc[0]);
    /* Assembled weapons (bot_state.c "weapons") */
    FIELD("indices.weapons", vs_InventoryIndices, weapons[0]);
    len += snprintf(buf + len, cap - len,
        ",\"inventory.weapons\":[%u,%u],\"inventory.blades\":[%u,%u],\"inventory.grips\":[%u,%u]",
        OFFSET(__typeof__(vs_main_inventory), weapons), (unsigned)sizeof vs_main_inventory.weapons[0],
        OFFSET(__typeof__(vs_main_inventory), blades), (unsigned)sizeof vs_main_inventory.blades[0],
        OFFSET(__typeof__(vs_main_inventory), grips), (unsigned)sizeof vs_main_inventory.grips[0]);
    FIELD("weapon.blade", vs_InventoryWeapon, blade);
    FIELD("weapon.grip", vs_InventoryWeapon, grip);
    FIELD("weapon.isEquipped", vs_InventoryWeapon, isEquipped);
    FIELD("blade.id", vs_InventoryBlade, id);
    FIELD("blade.category", vs_InventoryBlade, category);
    /* All blades (bot_state.c "blades") */
    FIELD("indices.blades", vs_InventoryIndices, blades[0]);
    FIELD("blade.material", vs_InventoryBlade, material);
    FIELD("blade.assembled", vs_InventoryBlade, assembledWeaponIndex);
    FIELD("blade.strength", vs_InventoryBlade, strength);
    FIELD("blade.intelligence", vs_InventoryBlade, intelligence);
    FIELD("blade.agility", vs_InventoryBlade, agility);
    FIELD("blade.maxDp", vs_InventoryBlade, maxDp);
    FIELD("blade.maxPp", vs_InventoryBlade, maxPp);
    BITS("blade.damageType", vs_InventoryBlade, damageType);
    FIELD("blade.currentDp", vs_InventoryBlade, currentDp);
    FIELD("blade.currentPp", vs_InventoryBlade, currentPp);
    /* Armour and shields (bot_state.c "armor", "shields") */
    FIELD("indices.armor", vs_InventoryIndices, armor[0]);
    FIELD("indices.shields", vs_InventoryIndices, shields[0]);
    len += snprintf(buf + len, cap - len, ",\"inventory.armor\":[%u,%u],\"inventory.shields\":[%u,%u]",
        OFFSET(__typeof__(vs_main_inventory), armor), (unsigned)sizeof vs_main_inventory.armor[0],
        OFFSET(__typeof__(vs_main_inventory), shields), (unsigned)sizeof vs_main_inventory.shields[0]);
    FIELD("armor.id", vs_InventoryArmor, id);
    FIELD("armor.category", vs_InventoryArmor, category);
    FIELD("armor.limb", vs_InventoryArmor, limb);
    FIELD("armor.strength", vs_InventoryArmor, strength);
    FIELD("armor.intelligence", vs_InventoryArmor, intelligence);
    FIELD("armor.material", vs_InventoryArmor, material);
    FIELD("armor.currentDp", vs_InventoryArmor, currentDp);
    FIELD("armor.maxDp", vs_InventoryArmor, maxDp);
    FIELD("shield.isEquipped", vs_InventoryShield, isEquipped);
    len += snprintf(buf + len, cap - len, ",\"shield.base\":[%u,%u,0]",
        OFFSET(vs_InventoryShield, base), (unsigned)sizeof(vs_InventoryArmor));
    FIELD("grip.id", vs_InventoryGrip, id);
    FIELD("menuItem.state", vs_MenuItem, state);
    FIELD("menuItem.highlighted", vs_MenuItem, highlighted);
    FIELD("menuItem.y", vs_MenuItem, y);
    SIZE("menuItem.size", vs_MenuItem);
    FIELD("misc.id", vs_InventoryMisc, id);
    FIELD("misc.count", vs_InventoryMisc, count);
    len += snprintf(buf + len, cap - len, ",\"misc.size\":%u", (unsigned)sizeof(vs_InventoryMisc));
    len += snprintf(buf + len, cap - len, ",\"role.enemies\":%u",
        (unsigned)(actorRoleEngagedEnemy | actorRoleDisengagedEnemy));
    len += snprintf(buf + len, cap - len, ",\"actor.size\":%u,\"stats.size\":%u,\"model.size\":%u", (unsigned)sizeof(Actor),
        (unsigned)sizeof(vs_ActorStats), (unsigned)sizeof(D_800F4538_t));

    /* Learned actions, mapped abilities, chain timing (bot_state.c) */
    BITS("action.unlocked", vs_Action, unlocked);
    BITS("action.type", vs_Action, type);
    SIZE("action.size", vs_Action);
    FIELD("settings.chain", vs_Settings, mappedChainAbilities[0]);
    FIELD("settings.defense", vs_Settings, mappedDefenseAbilities[0]);
    {
        unsigned off[11];
        pc_chain_layout(off);
        len += snprintf(buf + len, cap - len,
            ",\"chain.hits\":%u,\"chain.timer\":%u,\"chain.window\":%u,\"chain.attempted\":%u,"
            "\"chain.successful\":%u,\"chain.previous\":%u,\"chain.size\":%u,"
            "\"chain.actions\":%u,\"chain.actionSize\":%u,\"chain.source\":%u,"
            "\"chain.actionIndex\":%u",
            off[0], off[1], off[2], off[3], off[4], off[5], off[6], off[7], off[8], off[9], off[10]);
    }

    /* Room data (bot_state.c room_state) */
    FIELD("room.doorsLen", MpdRoomSection, header.doorSectionLen);
    FIELD("room.section13Len", MpdRoomSection, header.section13Len);
    FIELD("room.cloudstonesLen", MpdRoomSection, header.cloudstoneSectionLen);
    FIELD("room.collisionMap", MpdRoomSection, collisionMapSection);
    FIELD("room.tileMap", MpdRoomSection, tileMap);
    FIELD("room.doors", MpdRoomSection, doorSection);
    FIELD("room.cloudstones", MpdRoomSection, cloudstoneSection);
    FIELD("room.section13", MpdRoomSection, section13);
    FIELD("room.sectionALen", MpdRoomSection, header.sectionALen);
    FIELD("room.sectionA", MpdRoomSection, sectionA);
    FIELD("room.sectionB", MpdRoomSection, sectionB);
    FIELD("sectionB.isWorkshop", MpdRoomSectionB, isWorkshop);
    FIELD("lockdoor.x", MpdRoomSectionA, unk0.unk0);
    FIELD("lockdoor.z", MpdRoomSectionA, unk0.unk2);
    FIELD("lockdoor.state", MpdRoomSectionA, unk0.unk8.lock.state);
    FIELD("lockdoor.key", MpdRoomSectionA, keyOrSigil);
    FIELD("lockdoor.unkE", MpdRoomSectionA, unkE);
    FIELD("lockdoor.unk12", MpdRoomSectionA, unk12);
    SIZE("lockdoor.size", MpdRoomSectionA);
    FIELD("cmap.width", MpdRoomCollisionMapSection, width);
    FIELD("cmap.height", MpdRoomCollisionMapSection, height);
    FIELD("cmap.unk4", MpdRoomCollisionMapSection, unk4);
    FIELD("cmap.unk6", MpdRoomCollisionMapSection, unk6);
    SIZE("cmap.size", MpdRoomCollisionMapSection);
    BITS("tile.shape", MpdTile, shape);
    BITS("tile.unk0_0", MpdTile, unk0_0);
    SIZE("tile.size", MpdTile);
    BITS("warp.x", vs_Warp, triggerTile.x);
    BITS("warp.z", vs_Warp, triggerTile.z);
    BITS("warp.surface", vs_Warp, triggerTile.surface);
    BITS("warp.unlockFlag", vs_Warp, unlockFlag);
    BITS("warp.unlockValue", vs_Warp, unlockValue);
    FIELD("warp.zndId", vs_Warp, zndId);
    FIELD("warp.mpdId", vs_Warp, mpdId);
    SIZE("warp.size", vs_Warp);
    FIELD("s13.unk0", MpdRoomSection13, unk0);
    FIELD("s13.unk2", MpdRoomSection13, unk2);
    FIELD("s13.unk4", MpdRoomSection13, unk4);
    FIELD("s13.unk6", MpdRoomSection13, unk6);
    FIELD("s13.unk8", MpdRoomSection13, unk8);
    FIELD("s13.unk10", MpdRoomSection13, unk10);
    FIELD("s13.unk12", MpdRoomSection13, unk12);
    SIZE("s13.size", MpdRoomSection13);
    FIELD("cs.x", MpdCloudstone, x);
    FIELD("cs.y", MpdCloudstone, y);
    FIELD("cs.z", MpdCloudstone, z);
    BITS("cs.docked", MpdCloudstone, docked);
    BITS("cs.toWaypoint", MpdCloudstone, toWaypoint);
    BITS("cs.rider", MpdCloudstone, rider);
    BITS("cs.needsRider", MpdCloudstone, needsRider);
    BITS("cs.stopped", MpdCloudstone, stopped);
    len += snprintf(buf + len, cap - len, ",\"cs.waypoints\":[%u,16]", OFFSET(MpdCloudstone, waypoints));
    SIZE("cs.size", MpdCloudstone);
    /* Actors and objects (bot_state.c actors) */
    FIELD("actor.id", Actor, id);
    FIELD("actor.subType", Actor, subType);
    BITS("actor.tileX", Actor, currentTile.x);
    BITS("actor.tileZ", Actor, currentTile.z);
    FIELD("obj.x", D_800F45E0_t, unk0.position.vx);
    FIELD("obj.y", D_800F45E0_t, unk0.position.vy);
    FIELD("obj.z", D_800F45E0_t, unk0.position.vz);
    BITS("obj.tileX", D_800F45E0_t, unk0.currentTile.x);
    BITS("obj.tileZ", D_800F45E0_t, unk0.currentTile.z);
    BITS("obj.type", D_800F45E0_t, unk16C.actorId);
    SIZE("obj.size", D_800F45E0_t);

    model.unk0.weaponDrawn = 1;
    for (i = 0; i < sizeof model.unk0; ++i) {
        if (bytes[i] != 0) {
            len += snprintf(buf + len, cap - len, ",\"model.weaponDrawn\":[%u,%u]",
                OFFSET(D_800F4538_t, unk0) + i, bytes[i]);
            break;
        }
    }
    len += snprintf(buf + len, cap - len, "}");
    return len;
}
