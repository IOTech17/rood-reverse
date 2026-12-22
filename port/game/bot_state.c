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
#include "src/SLUS_010.40/gameState.h"

#include <stdio.h>

extern int inGame;          /* main.c: 1 once the battle program runs */
extern u_int D_800F196C;    /* 146C.c: field/battle UI state (5 = menu open) */
extern int D_800F55F8;      /* 5BF94.c: effect particles in use */
extern int D_800F55F0;      /* 5BF94.c: particle pool size */
short getEventState(void);  /* 4DEA8.c: 4 while event scripts run */
int func_8008A4FC(void);     /* 146C.c: save point id under Ashley, 0 = none */

/* Emulated PS1 RAM (pc_platform.h): heap objects live here. */
#define RAM_START 0x80000000u
#define RAM_END   0x80400000u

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

/* One JSON object describing what the bot needs:
 *   in_game   1 when the battle program (field and combat) is running
 *   event     event script state (4 = a cutscene/script is running)
 *   hp, mp    Ashley's [current, max]
 *   pos       Ashley's world position [x, y, z]
 *   drawn     1 when Ashley's weapon is drawn (battle mode)
 *   room      [zone, room] most recently entered (vs_battle_spawnPoint)
 *   ui        the battle loop's UI state (146C.c D_800F196C; 1 = free
 *             control, 5 = a menu is open)
 *   delay     Ashley's action delay (menus and attacks wait for 0)
 *   particles [in use, pool size] of the effect particle pool
 *   menu      submenu open in the main menu (vs_battle_menuState.currentMenu:
 *             7 = Data; 0x3F = none)
 *   save_point id of the save point Ashley stands on (0 = none; only
 *             read with free control, when the room is loaded)
 *   enemies   [[slot, hp, maxHp, x, y, z, role], ...] for enemy actors
 *   items     [[id, count], ...] misc (consumable) items carried
 *   effect    id of the last action effect requested (D_800F5230.effectId:
 *             attacks, techniques and spells of anyone in the fight)
 * Returns the length written to buf. */
int pc_bot_state(char* buf, int cap, long frame)
{
    char item[160];
    int len, i, first = 1;
    Actor* ashley;
    D_800F4538_t* model;

    if (cap < 64) {
        return 0;
    }
    snprintf(item, sizeof item, "{\"frame\":%ld,\"in_game\":%d", frame, inGame);
    len = put(buf, 0, cap, item);
    if (!inGame) {
        return put(buf, len, cap, "}");
    }
    snprintf(item, sizeof item, ",\"event\":%d,\"ui\":%u,\"room\":[%d,%d],\"particles\":[%d,%d],\"menu\":%d,\"effect\":%d",
        getEventState(), D_800F196C, vs_battle_spawnPoint.zndId, vs_battle_spawnPoint.mpdId,
        D_800F55F8, D_800F55F0, vs_battle_menuState.currentMenu, D_800F5230.effectId);
    len = put(buf, len, cap, item);

    ashley = vs_battle_actors[0];
    if (D_800F196C == 1 && in_ram(ashley, sizeof *ashley)) {
        snprintf(item, sizeof item, ",\"save_point\":%d", func_8008A4FC());
        len = put(buf, len, cap, item);
    }
    if (in_ram(ashley, sizeof *ashley) && in_ram(ashley->stats, sizeof *ashley->stats)) {
        snprintf(item, sizeof item, ",\"hp\":[%d,%d],\"mp\":[%d,%d]", ashley->stats->currentHP,
            ashley->stats->maxHP, ashley->stats->currentMP, ashley->stats->maxMP);
        len = put(buf, len, cap, item);
        snprintf(item, sizeof item, ",\"delay\":%u", ashley->stats->actionDelay);
        len = put(buf, len, cap, item);
    }
    model = D_800F4538[0];
    if (in_ram(model, sizeof *model)) {
        snprintf(item, sizeof item, ",\"pos\":[%d,%d,%d],\"drawn\":%d",
            model->unk0.position.vx, model->unk0.position.vy, model->unk0.position.vz,
            model->unk0.weaponDrawn);
        len = put(buf, len, cap, item);
    }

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
    len = put(buf, len, cap, "],\"items\":[");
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
    return put(buf, len, cap, "]}");
}
