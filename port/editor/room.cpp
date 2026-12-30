// Room window: the current room's chests (lock, key, opened flag) and their
// loot, edited through the editor's commands (undo, saved edits). Everything
// is read and written by path on the room data the game loaded
// (vs_battle_roomData.section13[i], the MPD's chest records), so the window
// needs no copy of the game's structures.
//
// Item names come from the disc's MENU/ITEMNAME.BIN (24-byte game text
// entries, indexed by item id like the game's menus).

#include "editor_internal.h"

#include "imgui.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

namespace ed {

const char* const kRoom = "Room";
bool roomFocus;

// Game text to ASCII (as bot_state.c game_text / roomnames.py).
std::string game_text(const unsigned char* b, size_t n)
{
    std::string out;
    for (size_t j = 0; j < n; ++j) {
        unsigned c = b[j];
        if (c == 0xE7) {
            break;
        }
        if (c >= 0xF0) { // a control code and its byte: a spacing
            out += ' ';
            ++j;
            continue;
        }
        out += c < 10 ? (char)('0' + c) : c < 36 ? (char)(55 + c) : c < 62 ? (char)(61 + c)
            : c == 0x8F ? ' ' : c == 0x96 ? '\'' : c == 0xA7 ? '-' : '?';
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

void room_focus() { roomFocus = true; }

namespace {

const char* const kRoomData = "vs_battle_roomData";
const int kChestOpenedFlags = 0x3C0; // vs_main_stateFlags byte of chest flag 0 (bot_state.c)

std::vector<std::string> itemNames;
bool namesLoaded;
char itemFilter[64];


void load_names(const PcEditorHost& host)
{
    namesLoaded = true;
    if (host.read_disc_file == nullptr) {
        return;
    }
    void* data = nullptr;
    uint32_t size = host.read_disc_file("MENU/ITEMNAME.BIN", &data);
    for (uint32_t off = 0; off + 24 <= size; off += 24) {
        itemNames.push_back(game_text((const unsigned char*)data + off, 24));
    }
    free(data);
}

std::string item_name(long id)
{
    if (id <= 0) {
        return "-";
    }
    std::string n = (size_t)id < itemNames.size() ? itemNames[id] : std::string();
    return n.empty() ? "#" + std::to_string(id) : n + " (" + std::to_string(id) + ")";
}

bool get(const std::string& path, long* v)
{
    Location loc;
    uint64_t raw;
    if (!resolve_path(path, &loc) || !read_raw(loc, &raw)) {
        return false;
    }
    *v = (long)raw;
    if (loc.bitSize == 0 && loc.size == 2 && (raw & 0x8000)) {
        *v = (long)(int16_t)raw; // shorts: tile coordinates and flags can be signed
    }
    return true;
}

long get_or(const std::string& path, long fallback)
{
    long v;
    return get(path, &v) ? v : fallback;
}

// Sets an item id; a loot slot also needs its difficultyFlags (the game
// gives a slot only if they allow the current difficulty: 3 = both, as the
// game itself sets them), so they are set too when still 0.
void set_item(const std::string& path, const std::string& flagsPath, uint64_t id)
{
    edit_set(path, id);
    if (id != 0 && !flagsPath.empty() && get_or(flagsPath, 0) == 0) {
        edit_set(flagsPath, 3);
    }
}

// A popup to pick an item id (filtered by name); edits `path` on choice.
void item_picker(const std::string& path, const char* popup, const std::string& flagsPath = "")
{
    if (!ImGui::BeginPopup(popup)) {
        return;
    }
    ImGui::SetNextItemWidth(240);
    if (ImGui::IsWindowAppearing()) {
        ImGui::SetKeyboardFocusHere();
        itemFilter[0] = 0;
    }
    ImGui::InputTextWithHint("##find", "item name", itemFilter, sizeof itemFilter);
    if (ImGui::Selectable("(none)")) {
        set_item(path, flagsPath, 0);
    }
    if (ImGui::BeginChild("items", ImVec2(300, 260))) {
        for (size_t i = 1; i < itemNames.size(); ++i) {
            if (itemNames[i].empty()) {
                continue;
            }
            if (itemFilter[0] && SDL_strcasestr(itemNames[i].c_str(), itemFilter) == nullptr) {
                continue;
            }
            char label[64];
            snprintf(label, sizeof label, "%4zu  %s", i, itemNames[i].c_str());
            if (ImGui::Selectable(label)) {
                set_item(path, flagsPath, i);
                ImGui::CloseCurrentPopup();
            }
        }
    }
    ImGui::EndChild();
    ImGui::EndPopup();
}

// One loot row: what it is, its item (click to change), and a count for misc.
void loot_row(const char* what, const std::string& idPath, const std::string& countPath,
    const std::string& flagsPath)
{
    long id = get_or(idPath, -1);
    if (id < 0) {
        return;
    }
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextDisabled("%s", what);
    ImGui::TableNextColumn();
    std::string popup = "pick##" + idPath;
    ImGui::PushID(idPath.c_str());
    if (ImGui::Selectable(item_name(id).c_str())) {
        ImGui::OpenPopup(popup.c_str());
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s\nclick to change", idPath.c_str());
    }
    item_picker(idPath, popup.c_str(), flagsPath);
    if (id > 0 && !flagsPath.empty() && get_or(flagsPath, 0) == 0) {
        ImGui::SameLine();
        ImGui::TextDisabled("(not given: difficulty flags 0)");
    }
    ImGui::TableNextColumn();
    if (!countPath.empty() && id > 0) {
        int count = (int)get_or(countPath, 0);
        ImGui::SetNextItemWidth(-1);
        if (ImGui::InputInt("##count", &count, 1, 1, ImGuiInputTextFlags_EnterReturnsTrue)) {
            if (count >= 0 && count <= 99) {
                edit_set(countPath, (uint64_t)count);
            }
        }
    }
    ImGui::PopID();
}

void chest(int i)
{
    char base[64];
    snprintf(base, sizeof base, "%s.section13[%d]", kRoomData, i);
    std::string b = base;
    long x = get_or(b + ".unk0", 0), z = get_or(b + ".unk2", 0);
    long lock = get_or(b + ".unkC", 0), key = get_or(b + ".unkE", 0), flag = get_or(b + ".unk10", 0);
    char flagPath[64];
    snprintf(flagPath, sizeof flagPath, "vs_main_stateFlags+%ld", flag + kChestOpenedFlags);
    long opened = get_or(flagPath, 0);
    static const char* const locks[] = { "no lock", "key", "bound by magic", "locked" };
    const char* lockName = (lock >= 0 && lock < 4) ? locks[lock] : "?";

    char title[128];
    snprintf(title, sizeof title, "Chest %d  tile %ld,%ld  %s%s###chest%d", i, x, z, lockName,
        opened ? "  (opened)" : "", i);
    ImGui::SetNextItemOpen(true, ImGuiCond_Once);
    if (!ImGui::TreeNode(title)) {
        return;
    }
    int l = (int)lock;
    ImGui::SetNextItemWidth(160);
    if (ImGui::Combo("Lock", &l, locks, 4) && l != lock) {
        edit_set(b + ".unkC", (uint64_t)l);
    }
    if (lock == 1) {
        ImGui::SameLine();
        std::string popup = "key##" + b;
        if (ImGui::SmallButton(("Key: " + item_name(key)).c_str())) {
            ImGui::OpenPopup(popup.c_str());
        }
        item_picker(b + ".unkE", popup.c_str());
    }
    ImGui::SameLine();
    if (opened) {
        if (ImGui::SmallButton("Close it again")) {
            edit_set(flagPath, 0);
        }
    } else {
        ImGui::TextDisabled("not opened (flag %ld)", flag);
    }
    if (ImGui::BeginTable("loot", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 70);
        ImGui::TableSetupColumn("Item", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Count", ImGuiTableColumnFlags_WidthFixed, 90);
        std::string L = b + ".unk14";
        loot_row("weapon", L + ".weapon.blade.id", "", L + ".weapon.difficultyFlags");
        loot_row("blade", L + ".blade.blade.id", "", L + ".blade.difficultyFlags");
        loot_row("grip", L + ".grip.grip.id", "", L + ".grip.difficultyFlags");
        loot_row("shield", L + ".shield.shield.id", "", L + ".shield.difficultyFlags");
        loot_row("armor", L + ".armor[0].armor.id", "", L + ".armor[0].difficultyFlags");
        loot_row("armor", L + ".armor[1].armor.id", "", L + ".armor[1].difficultyFlags");
        loot_row("accessory", L + ".accessory.accessory.id", "", L + ".accessory.difficultyFlags");
        loot_row("gem", L + ".gem.gem.id", "", L + ".gem.difficultyFlags");
        for (int k = 0; k < 3; ++k) {
            char m[96];
            snprintf(m, sizeof m, "%s.misc[%d]", L.c_str(), k);
            loot_row("misc", std::string(m) + ".id", std::string(m) + ".count", std::string(m) + ".difficultyFlags");
        }
        ImGui::EndTable();
    }
    ImGui::TreePop();
}

} // namespace

std::string item_label(const PcEditorHost& host, long id)
{
    if (!namesLoaded) {
        load_names(host);
    }
    return item_name(id);
}

void room_window(bool* show, const PcEditorHost& host)
{
    if (!*show) {
        return;
    }
    if (!namesLoaded) {
        load_names(host);
    }
    if (roomFocus) {
        ImGui::SetNextWindowFocus();
        roomFocus = false;
    }
    if (!ImGui::Begin(kRoom, show)) {
        ImGui::End();
        return;
    }
    long zone = get_or("vs_battle_spawnPoint.zndId", -1), room = get_or("vs_battle_spawnPoint.mpdId", -1);
    long len = get_or(std::string(kRoomData) + ".header.section13Len", -1);
    Location probe;
    if (zone < 0 || len < 0) {
        ImGui::TextDisabled("No room data (the inspector's types are missing, or not in game).");
    } else if (!resolve_path(std::string(kRoomData) + ".section13[0]", &probe) && len > 0) {
        ImGui::Text("Zone %ld room %ld: room data not loaded.", zone, room);
    } else {
        long n = len / 0x24C; // sizeof(MpdRoomSection13)
        if (probe.size > 0) {
            n = len / (long)probe.size;
        }
        ImGui::Text("Zone %ld room %ld: %ld chest%s", zone, room, n, n == 1 ? "" : "s");
        botcheck_ui(host, zone, room);
        if (itemNames.empty()) {
            ImGui::TextDisabled("(item names: MENU/ITEMNAME.BIN not found on the disc)");
        }
        ImGui::Separator();
        for (long i = 0; i < n && i < 64; ++i) {
            chest((int)i);
        }
        ImGui::Separator();
        lights_ui();
        spawns_ui();
    }
    ImGui::End();
}

} // namespace ed
