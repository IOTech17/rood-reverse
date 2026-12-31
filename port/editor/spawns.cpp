// Spawn edits: remove or copy the enemies and objects a room creates when it
// loads. The room's spawn list (zoneContext.mpdEnemies: 40-byte entries,
// MpdEnemy for enemies, MpdObjectSpawn for objects) is edited right after it
// is loaded (146C.c loadMpdEnemySection, PLATFORM_PC), so the game creates
// everything with its own code: a copy behaves as the original, and a copied
// crate sets its floor heights as the original does.
//
// Scenes (event scripts) name actors by slot: an enemy with a fixed slot is
// a scene actor, neither removed (room 3/0's opening scene crashed moving
// it) nor copied (the copy fought during that scene). Regular rooms' enemies
// have slot 0 (any free one): those and objects can be removed and copied.
// The game keeps per-room enemy state (defeated, ...) by list index, so:
//   - a removed enemy is hidden (MpdEnemy.hidden, as the game does, plus a
//     visibility test that holds while Ashley lives: saved room state
//     restores "hidden" only), a
//     removed object gets a spawn condition that never holds;
//   - copies are added after the original entries.
//
// Saved in the layer file next to the field edits:
//   {"spawn": "remove", "index": 3, "room": [9, 3]}
//   {"spawn": "copy", "index": 2, "x": 14, "z": 9, "room": [9, 3]}
// x, z: the copy's tile. Edits apply each time their room loads.

#include "editor_internal.h"

#include "imgui.h"

#include <SDL3/SDL.h>

#include <stdio.h>
#include <string.h>

#include <vector>

namespace ed {

namespace {

struct SpawnEdit {
    int zone, room;
    int index;
    bool remove;
    int x, z; // copies: the tile
};

std::vector<SpawnEdit> layerSpawns;   // from the loaded layer
std::vector<SpawnEdit> sessionSpawns; // made in this session

// The list as the game last loaded it.
int lastZone = -1, lastRoom = -1, lastOriginal = 0;

const int kEntry = 40;
// MpdEnemy (zone.h) and MpdObjectSpawn (146C.c) byte offsets.
const int kType = 0, kEnemyIndex = 1, kEnemySettings = 16, kEnemyHidden = 2, kEnemyId = 4, kEnemySlot = 5,
          kEnemyStatTest = 7, kEnemyStatValue = 10, kEnemyX = 12, kEnemyZ = 14;
const int kObjFlagMin = 6, kObjFlagMax = 7, kObjSlot = 8, kObjX = 10, kObjZ = 11, kObjModel = 14;

void edits_for(int zone, int room, std::vector<SpawnEdit>& out)
{
    for (const auto* list : { &layerSpawns, &sessionSpawns }) {
        for (const SpawnEdit& e : *list) {
            if (e.zone == zone && e.room == room) {
                out.push_back(e);
            }
        }
    }
}

long now(const char* path)
{
    long v;
    return read_num(path, &v) ? v : -1;
}

void write_one(FILE* f, const SpawnEdit& e)
{
    if (e.remove) {
        fprintf(f, "{\"spawn\": \"remove\", \"index\": %d, \"room\": [%d, %d]}\n", e.index, e.zone, e.room);
    } else {
        fprintf(f, "{\"spawn\": \"copy\", \"index\": %d, \"x\": %d, \"z\": %d, \"room\": [%d, %d]}\n", e.index, e.x,
            e.z, e.zone, e.room);
    }
}

} // namespace

bool spawn_parse_line(const char* line)
{
    if (strstr(line, "\"spawn\"") == nullptr) {
        return false;
    }
    SpawnEdit e {};
    const char* r = strstr(line, "\"room\"");
    const char* i = strstr(line, "\"index\"");
    if (r == nullptr || i == nullptr || sscanf(strchr(r, '['), "[%d , %d]", &e.zone, &e.room) != 2
        || sscanf(strchr(i, ':') + 1, "%d", &e.index) != 1) {
        return true; // a spawn line, but broken: skipped
    }
    e.remove = strstr(line, "\"remove\"") != nullptr;
    if (!e.remove) {
        const char* x = strstr(line, "\"x\"");
        const char* z = strstr(line, "\"z\"");
        if (x == nullptr || z == nullptr || sscanf(strchr(x, ':') + 1, "%d", &e.x) != 1
            || sscanf(strchr(z, ':') + 1, "%d", &e.z) != 1) {
            return true;
        }
    }
    layerSpawns.push_back(e);
    return true;
}

void spawn_layer_clear() { layerSpawns.clear(); }

void spawn_write(FILE* f, bool withLayer)
{
    if (withLayer) {
        for (const SpawnEdit& e : layerSpawns) {
            write_one(f, e);
        }
    }
    for (const SpawnEdit& e : sessionSpawns) {
        write_one(f, e);
    }
}

int spawn_session_count() { return (int)sessionSpawns.size(); }

bool spawn_test(const char* token)
{
    int index, x, z;
    long zone = now("vs_battle_spawnPoint.zndId"), room = now("vs_battle_spawnPoint.mpdId");
    if (sscanf(token, "remove:%d", &index) == 1) {
        sessionSpawns.push_back({ (int)zone, (int)room, index, true, 0, 0 });
        return true;
    }
    if (sscanf(token, "copy:%d:%d:%d", &index, &x, &z) == 3) {
        sessionSpawns.push_back({ (int)zone, (int)room, index, false, x, z });
        return true;
    }
    return false;
}

// The Room window's section: the spawn list and this session's changes.
void spawns_ui()
{
    long zone = now("vs_battle_spawnPoint.zndId"), room = now("vs_battle_spawnPoint.mpdId");
    long count = now("zoneContext.mpdEnemyCount");
    Location first;
    ImGui::SeparatorText("Spawns");
    if (count <= 0 || !resolve_path("zoneContext.mpdEnemies[0]", &first)
        || !readable(first.addr, (size_t)count * kEntry)) {
        ImGui::TextDisabled("This room creates no enemies or objects.");
        return;
    }
    int original = (zone == lastZone && room == lastRoom) ? lastOriginal : (int)count;
    ImGui::TextDisabled("Changes apply when the room loads again (leave and come back).");
    if (ImGui::BeginTable("spawns", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
        for (long i = 0; i < count; ++i) {
            const unsigned char* e = (const unsigned char*)first.addr + i * kEntry;
            bool enemy = e[kType] == 0;
            ImGui::PushID((int)i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Text("%ld", i);
            ImGui::TableNextColumn();
            if (enemy) {
                ImGui::Text("enemy %d%s", e[kEnemyId], e[kEnemyHidden] ? " (hidden)" : "");
            } else {
                ImGui::Text("object %04X", e[kObjModel] | e[kObjModel + 1] << 8);
            }
            ImGui::TableNextColumn();
            ImGui::Text("tile %d, %d", enemy ? e[kEnemyX] : e[kObjX], enemy ? e[kEnemyZ] : e[kObjZ]);
            ImGui::TableNextColumn();
            if (i >= original) {
                ImGui::TextDisabled("a copy");
            } else {
                bool removed = false;
                for (const SpawnEdit& s : sessionSpawns) {
                    removed = removed || (s.zone == zone && s.room == room && s.index == i && s.remove);
                }
                if (removed) {
                    if (ImGui::SmallButton("Restore")) {
                        for (size_t k = 0; k < sessionSpawns.size(); ++k) {
                            const SpawnEdit& s = sessionSpawns[k];
                            if (s.zone == zone && s.room == room && s.index == i && s.remove) {
                                sessionSpawns.erase(sessionSpawns.begin() + (long)k);
                                break;
                            }
                        }
                    }
                } else {
                    // Scenes name actors by slot: an enemy with a fixed slot may be
                    // one a scene moves (removing it would crash the scene).
                    bool scripted = enemy && e[kEnemySlot] != 0;
                    ImGui::BeginDisabled(scripted);
                    if (ImGui::SmallButton("Remove")) {
                        sessionSpawns.push_back({ (int)zone, (int)room, (int)i, true, 0, 0 });
                    }
                    ImGui::EndDisabled();
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayNormal)) {
                        if (scripted) {
                            ImGui::SetTooltip("Kept: an actor with a fixed slot (%d) may be used by\n"
                                              "this room's scenes, which would crash without it.",
                                e[kEnemySlot]);
                        } else {
                            ImGui::SetTooltip("Removed when the room loads.%s",
                                enemy ? "" : "\nObjects may be used by the room's scripts: check with a run.");
                        }
                    }
                }
                ImGui::SameLine();
                ImGui::BeginDisabled(enemy && e[kEnemySlot] != 0);
                bool copy = ImGui::SmallButton("Copy");
                ImGui::EndDisabled();
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayNormal)) {
                    ImGui::SetTooltip(enemy && e[kEnemySlot] != 0
                            ? "A scene actor (fixed slot): a copy would fight during the scene."
                            : "A copy one tile further along x (move it below).");
                }
                if (copy) {
                    int x = (enemy ? e[kEnemyX] : e[kObjX]) + 1, z = enemy ? e[kEnemyZ] : e[kObjZ];
                    sessionSpawns.push_back({ (int)zone, (int)room, (int)i, false, x, z });
                }
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    bool any = false;
    for (size_t k = 0; k < sessionSpawns.size(); ++k) {
        SpawnEdit& s = sessionSpawns[k];
        if (s.zone != zone || s.room != room) {
            continue;
        }
        if (!any) {
            ImGui::TextUnformatted("Changes to this room:");
            any = true;
        }
        ImGui::PushID((int)(1000 + k));
        if (s.remove) {
            ImGui::BulletText("remove entry %d", s.index);
        } else {
            ImGui::BulletText("copy of entry %d at tile", s.index);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8);
            int xz[2] = { s.x, s.z };
            if (ImGui::DragInt2("##tile", xz, 0.2f, 0, 255)) {
                s.x = xz[0];
                s.z = xz[1];
            }
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Undo")) {
            sessionSpawns.erase(sessionSpawns.begin() + (long)k);
            ImGui::PopID();
            break;
        }
        ImGui::PopID();
    }
}

} // namespace ed

// See pc_editor.h.
extern "C" PC_EDITOR_API int pc_editor_spawns(int zone, int room, const void* list, int count, void* out)
{
    using namespace ed;
    std::vector<SpawnEdit> edits;
    edits_for(zone, room, edits);
    if (out == nullptr) {
        lastZone = zone;
        lastRoom = room;
        lastOriginal = count;
        static const bool log = SDL_getenv("VS_SPAWN_LOG") != nullptr; // QA: each loaded list
        for (int i = 0; log && i < count; ++i) {
            const unsigned char* e = (const unsigned char*)list + i * kEntry;
            if (e[kType] == 0) {
                SDL_Log("spawns: room %d/%d entry %d: enemy %d slot %d tile %d,%d%s", zone, room, i, e[kEnemyId],
                    e[kEnemySlot], e[kEnemyX], e[kEnemyZ], e[kEnemyHidden] ? " hidden" : "");
            } else {
                SDL_Log("spawns: room %d/%d entry %d: object %04X slot %d tile %d,%d", zone, room, i,
                    e[kObjModel] | e[kObjModel + 1] << 8, e[kObjSlot], e[kObjX], e[kObjZ]);
            }
        }
    }
    if (edits.empty() || count <= 0) {
        return -1;
    }
    int copies = 0;
    for (const SpawnEdit& e : edits) {
        copies += !e.remove && e.index >= 0 && e.index < count;
    }
    if (out == nullptr) {
        return count + copies;
    }
    unsigned char* o = (unsigned char*)out;
    memmove(o, list, (size_t)count * kEntry);
    // Slots taken by the list (an enemy's 0 is "any free one").
    bool used[16] = { true, true };
    for (int i = 0; i < count; ++i) {
        const unsigned char* e = o + i * kEntry;
        int s = e[kType] == 0 ? e[kEnemySlot] : e[kObjSlot];
        if (s < 16) {
            used[s] = true;
        }
    }
    int n = count;
    for (const SpawnEdit& e : edits) {
        if (e.index < 0 || e.index >= count) {
            SDL_Log("spawns: room %d/%d: no entry %d", zone, room, e.index);
            continue;
        }
        if (e.remove) {
            unsigned char* p = o + e.index * kEntry;
            if (p[kType] == 0 && p[kEnemySlot] != 0) {
                SDL_Log("spawns: room %d/%d: entry %d not removed: the room's scenes may use it (fixed slot %d)", zone,
                    room, e.index, p[kEnemySlot]);
                continue;
            }
            if (p[kType] == 0) {
                // Hidden, plus a visibility test that holds while Ashley
                // lives (statTest 1, statValue 0): the room's remembered
                // enemy state (also in saves) restores "hidden" only.
                p[kEnemyHidden] = 1;
                p[kEnemyStatTest] = 1;
                p[kEnemyStatValue] = p[kEnemyStatValue + 1] = 0;
            } else {
                p[kObjFlagMin] = 0xFF; // flag >= 255 and <= 0: never
                p[kObjFlagMax] = 0;
            }
            SDL_Log("spawns: room %d/%d: entry %d removed", zone, room, e.index);
            continue;
        }
        // From the room's own list: a copy of a removed entry is a move.
        const unsigned char* src = (const unsigned char*)list + e.index * kEntry;
        if (src[kType] == 0 && src[kEnemySlot] != 0) {
            SDL_Log("spawns: room %d/%d: entry %d not copied: a scene actor (fixed slot %d)", zone, room, e.index,
                src[kEnemySlot]);
            continue;
        }
        unsigned char* p = o + n * kEntry;
        memcpy(p, src, kEntry);
        if (p[kType] == 0) {
            p[kEnemyIndex] = (unsigned char)n; // the game remembers its state by its place in the list
            // Its number in the room (settings bits 0-3), which other enemies may follow.
            int number = 0;
            for (int i = 0; i < n && number < 15; ++i) {
                const unsigned char* q = o + i * kEntry;
                if (q[kType] == 0 && (q[kEnemySettings] & 15) == number) {
                    ++number;
                    i = -1;
                }
            }
            p[kEnemySettings] = (unsigned char)((p[kEnemySettings] & 0xF0) | number);
            p[kEnemySlot] = 0; // the game picks a free actor slot
            p[kEnemyHidden] = 0;
            p[kEnemyX] = (unsigned char)e.x;
            p[kEnemyZ] = (unsigned char)e.z;
        } else {
            int s = 15;
            while (s > 1 && used[s]) {
                --s;
            }
            if (s <= 1) {
                SDL_Log("spawns: room %d/%d: no free slot for a copy of entry %d", zone, room, e.index);
                continue;
            }
            used[s] = true;
            p[kObjSlot] = (unsigned char)s;
            p[kObjX] = (unsigned char)e.x;
            p[kObjZ] = (unsigned char)e.z;
        }
        SDL_Log("spawns: room %d/%d: entry %d copied to tile %d, %d", zone, room, e.index, e.x, e.z);
        ++n;
    }
    // Copies that found no slot leave zeroed entries out: n is what was written.
    for (int i = n; i < count + copies; ++i) {
        memset(o + i * kEntry, 0, kEntry);
        o[i * kEntry + kEnemyHidden] = 1; // an empty, hidden enemy entry
    }
    return n;
}
