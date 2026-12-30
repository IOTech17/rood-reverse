// Edits as commands: every change made in the editor is a command with the
// value before and after, so it can be undone and redone, listed, saved and
// applied again. Commands name their target by path (decomp names: see
// resolve_path), never by address, so a saved list stays meaningful across
// builds as long as the names exist.
//
// Saved file (one edit per line, JSON):
//   {"path": "vs_battle_actors[0]*.unk8", "value": 12}
//   {"path": "vs_battle_roomData.section13[0].unk14.misc[2].id", "value": 446, "room": [50, 1]}
// value is the raw number written (for float fields, its bits). An edit of
// the room data carries its room: loaded as a layer (--edits FILE, or Apply
// saved), it is written again each time that room's data is loaded, so it
// works in every run, the bot's headless ones included.

#include "editor_internal.h"

#include "imgui.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

namespace ed {

const char* const kEdits = "Edits";

namespace {

struct Edit {
    std::string path;
    uint64_t before, after;
    int zone = -1, room = -1; // room edits: the room whose data they change
    int group = 0;            // edits of one group are undone and redone together
};

const char* const kRoomPrefix = "vs_battle_roomData";

// Data that belongs to the room being played (its loaded sections, its
// actors and objects): edits of it are saved with the room.
bool room_local(const std::string& path)
{
    static const char* const roots[] = { "vs_battle_roomData", "D_800F4538", "D_800F45E0", "vs_battle_actors" };
    for (const char* r : roots) {
        size_t n = strlen(r);
        if (path.compare(0, n, r) == 0 && (path.size() == n || strchr(".[*+", path[n]))) {
            return true;
        }
    }
    return false;
}

// The loaded layer, and the room data it was last applied to.
std::vector<Edit> layer;
long appliedZone = -2, appliedRoom = -2;
std::vector<size_t> pendingEdits; // layer edits of this room visit not written yet
int pendingFrames;
int groupDepth, groupNext = 1, groupNow; // edit groups: one undo step
uint64_t appliedData;
bool globalsApplied;

std::vector<Edit> done;   // applied, oldest first
std::vector<Edit> undone; // undone, most recent last
std::string message;

std::string edits_path()
{
    char* pref = SDL_GetPrefPath("rood-reverse", "vagrantstory");
    if (pref == nullptr) {
        return "edits.jsonl";
    }
    std::string p = std::string(pref) + "edits.jsonl";
    SDL_free(pref);
    return p;
}

bool write_path(const std::string& path, uint64_t raw)
{
    Location loc;
    return resolve_path(path, &loc) && write_raw(loc, raw);
}

std::string json_escape(const std::string& s)
{
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') {
            o += '\\';
        }
        o += c;
    }
    return o;
}

// Reads the one shape this file has: {"path": "...", "value": N[, "room": [Z, R]]}.
bool parse_line(const char* line, std::string* path, uint64_t* value, int* zone, int* room)
{
    const char* r = strstr(line, "\"room\"");
    *zone = *room = -1;
    if (r != nullptr && sscanf(strchr(r, '['), "[%d , %d]", zone, room) != 2) {
        *zone = *room = -1;
    }
    const char* p = strstr(line, "\"path\"");
    const char* v = strstr(line, "\"value\"");
    if (p == nullptr || v == nullptr) {
        return false;
    }
    p = strchr(p + 6, '"');
    if (p == nullptr) {
        return false;
    }
    path->clear();
    for (++p; *p && *p != '"'; ++p) {
        if (*p == '\\' && p[1]) {
            ++p;
        }
        *path += *p;
    }
    v = strchr(v + 7, ':');
    if (v == nullptr) {
        return false;
    }
    char* end;
    *value = strtoull(v + 1, &end, 10);
    return end != v + 1;
}

void save_list()
{
    std::string file = edits_path();
    FILE* f = fopen(file.c_str(), "w");
    if (f == nullptr) {
        message = "cannot write " + file;
        return;
    }
    for (const Edit& e : done) {
        if (e.zone >= 0) {
            fprintf(f, "{\"path\": \"%s\", \"value\": %llu, \"room\": [%d, %d]}\n", json_escape(e.path).c_str(),
                (unsigned long long)e.after, e.zone, e.room);
        } else {
            fprintf(f, "{\"path\": \"%s\", \"value\": %llu}\n", json_escape(e.path).c_str(),
                (unsigned long long)e.after);
        }
    }
    spawn_write(f, false);
    fclose(f);
    message = "saved " + std::to_string(done.size() + spawn_session_count()) + " edits to " + file;
}

long current(const char* path)
{
    Location loc;
    uint64_t raw;
    return resolve_path(path, &loc) && read_raw(loc, &raw) ? (long)raw : -1;
}

void apply_saved()
{
    std::string file = edits_path();
    if (!layer_load(file.c_str())) {
        message = "no saved edits (" + file + ")";
        return;
    }
    appliedZone = appliedRoom = -2; // apply now
    globalsApplied = false;
    layer_tick();
    message = "loaded " + std::to_string(layer.size()) + " edits as a layer: room edits apply whenever their room loads";
}

} // namespace

bool edit_set(const std::string& path, uint64_t raw)
{
    Location loc;
    uint64_t before;
    if (!resolve_path(path, &loc) || !read_raw(loc, &before) || !write_raw(loc, raw)) {
        return false;
    }
    int bits = loc.bitSize ? loc.bitSize : (int)loc.size * 8;
    if (bits > 0 && bits < 64) {
        raw &= (1ull << bits) - 1; // the field's own bits: -64 in a short is 65472
    }
    // In a group (a colour drag), a path already changed keeps one entry.
    if (groupDepth > 0) {
        for (Edit& d : done) {
            if (d.group == groupNow && d.path == path) {
                d.after = raw;
                undone.clear();
                return true;
            }
        }
    }
    Edit e { path, before, raw };
    if (room_local(path)) {
        e.zone = (int)current("vs_battle_spawnPoint.zndId");
        e.room = (int)current("vs_battle_spawnPoint.mpdId");
    }
    e.group = groupDepth > 0 ? groupNow : 0;
    done.push_back(e);
    undone.clear();
    return true;
}

void edit_group_begin()
{
    if (groupDepth++ == 0) {
        groupNow = groupNext++;
    }
}

void edit_group_end()
{
    if (groupDepth > 0) {
        --groupDepth;
    }
}

bool edits_save_layer_file(const char* file)
{
    FILE* f = fopen(file, "w");
    if (f == nullptr) {
        return false;
    }
    std::vector<const Edit*> all;
    for (const Edit& e : layer) {
        all.push_back(&e);
    }
    for (const Edit& e : done) {
        all.push_back(&e);
    }
    for (const Edit* e : all) {
        if (e->zone >= 0) {
            fprintf(f, "{\"path\": \"%s\", \"value\": %llu, \"room\": [%d, %d]}\n", json_escape(e->path).c_str(),
                (unsigned long long)e->after, e->zone, e->room);
        } else {
            fprintf(f, "{\"path\": \"%s\", \"value\": %llu}\n", json_escape(e->path).c_str(),
                (unsigned long long)e->after);
        }
    }
    spawn_write(f, true);
    fclose(f);
    return true;
}

bool layer_load(const char* file)
{
    FILE* f = fopen(file, "r");
    if (f == nullptr) {
        return false;
    }
    layer.clear();
    spawn_layer_clear();
    char line[1024];
    while (fgets(line, sizeof line, f) != nullptr) {
        Edit e;
        if (spawn_parse_line(line)) {
            continue;
        }
        if (parse_line(line, &e.path, &e.after, &e.zone, &e.room)) {
            layer.push_back(e);
        }
    }
    fclose(f);
    return true;
}

// Called once per frame (also headless): writes the layer's room edits when
// their room's data is (re)loaded, and its other edits once they resolve.
void layer_tick()
{
    if (layer.empty()) {
        return;
    }
    if (!globalsApplied) {
        int pending = 0;
        for (const Edit& e : layer) {
            if (e.zone < 0) {
                Location loc;
                if (resolve_path(e.path, &loc) && write_raw(loc, e.after)) {
                    SDL_Log("edits: %s = %llu", e.path.c_str(), (unsigned long long)e.after);
                } else {
                    ++pending;
                }
            }
        }
        globalsApplied = pending == 0;
    }
    long zone = current("vs_battle_spawnPoint.zndId"), room = current("vs_battle_spawnPoint.mpdId");
    Location data;
    uint64_t dataAddr = 0;
    // Every room has a collision map: its address tells a new load.
    if (zone < 0 || !resolve_path(std::string(kRoomPrefix) + ".collisionMapSection*", &data)) {
        return; // no room data yet
    }
    dataAddr = data.addr;
    if (zone != appliedZone || room != appliedRoom || dataAddr != appliedData) {
        appliedZone = zone;
        appliedRoom = room;
        appliedData = dataAddr;
        pendingEdits.clear();
        for (size_t i = 0; i < layer.size(); ++i) {
            if (layer[i].zone == zone && layer[i].room == room) {
                pendingEdits.push_back(i);
            }
        }
        pendingFrames = 0;
    }
    if (pendingEdits.empty()) {
        return;
    }
    // An object or actor may appear some frames after the room data: each
    // edit is written once, as soon as its path resolves (10 s at most).
    ++pendingFrames;
    for (size_t k = 0; k < pendingEdits.size();) {
        const Edit& e = layer[pendingEdits[k]];
        Location loc;
        if (resolve_path(e.path, &loc) && write_raw(loc, e.after)) {
            SDL_Log("edits: room %ld/%ld: %s = %llu", zone, room, e.path.c_str(), (unsigned long long)e.after);
            pendingEdits.erase(pendingEdits.begin() + k);
        } else if (pendingFrames > 600) {
            SDL_Log("edits: room %ld/%ld: %s not found", zone, room, e.path.c_str());
            pendingEdits.erase(pendingEdits.begin() + k);
        } else {
            ++k;
        }
    }
}

bool edits_can_undo() { return !done.empty(); }

bool edits_can_redo() { return !undone.empty(); }

void edits_undo()
{
    int group = done.empty() ? 0 : done.back().group;
    do {
        if (done.empty()) {
            return;
        }
        Edit e = done.back();
        done.pop_back();
        if (!write_path(e.path, e.before)) {
            message = "cannot undo " + e.path + " (not reachable now)";
        }
        undone.push_back(e);
    } while (group != 0 && !done.empty() && done.back().group == group);
}

void edits_redo()
{
    int group = undone.empty() ? 0 : undone.back().group;
    do {
        if (undone.empty()) {
            return;
        }
        Edit e = undone.back();
        undone.pop_back();
        if (!write_path(e.path, e.after)) {
            message = "cannot redo " + e.path + " (not reachable now)";
        }
        done.push_back(e);
    } while (group != 0 && !undone.empty() && undone.back().group == group);
}

void edits_menu()
{
    if (ImGui::MenuItem("Undo", "Ctrl+Z", false, !done.empty())) {
        edits_undo();
    }
    if (ImGui::MenuItem("Redo", "Ctrl+Y", false, !undone.empty())) {
        edits_redo();
    }
    ImGui::Separator();
    if (ImGui::MenuItem("Save the edit list")) {
        save_list();
    }
    if (ImGui::MenuItem("Apply the saved edits")) {
        apply_saved();
    }
}

void edits_window(bool* show)
{
    ImGuiIO& io = ImGui::GetIO();
    if (!io.WantTextInput) {
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Z)) {
            edits_undo();
        } else if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Y)) {
            edits_redo();
        }
    }
    if (!*show) {
        return;
    }
    if (!ImGui::Begin(kEdits, show)) {
        ImGui::End();
        return;
    }
    ImGui::BeginDisabled(done.empty());
    if (ImGui::Button("Undo")) {
        edits_undo();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(undone.empty());
    if (ImGui::Button("Redo")) {
        edits_redo();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Save")) {
        save_list();
    }
    ImGui::SameLine();
    if (ImGui::Button("Apply saved")) {
        apply_saved();
    }
    if (!message.empty()) {
        ImGui::TextWrapped("%s", message.c_str());
    }
    ImGui::Separator();
    if (done.empty() && undone.empty()) {
        ImGui::TextDisabled("No edits. Double-click a value in the Inspector to change it.");
    }
    for (size_t i = 0; i < done.size(); ++i) {
        const Edit& e = done[i];
        ImGui::Text("%s  %llu -> %llu", e.path.c_str(), (unsigned long long)e.before, (unsigned long long)e.after);
    }
    for (size_t i = undone.size(); i-- > 0;) {
        const Edit& e = undone[i];
        ImGui::TextDisabled("(undone) %s  %llu -> %llu", e.path.c_str(), (unsigned long long)e.before,
            (unsigned long long)e.after);
    }
    ImGui::End();
}

} // namespace ed
