// Scripts window: the room's event triggers and scripts, read-only for now.
//
// A room file holds three event parts (4DEA8.c loadMpdEventSections):
// triggers (when Ashley steps on a tile, interacts, ...), the entry script
// and up to 16 triggered scripts. port/tools/scripttool.py decodes them
// from the disc (or from the open mod's room file) with the command table
// of the decompilation; this window shows the result, and draws the
// trigger tiles over the Game panel.
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "editor_internal.h"
#include "imgui.h"

namespace ed {

const char* const kScripts = "Scripts";

namespace {

struct Condition {
    int id;
    std::string name;
    std::vector<int> args; // empty: none
};
struct Trigger {
    int kinds, script, evt;
    std::vector<Condition> conditions;
};
struct Command {
    int offset, op;
    std::string name, args;
};
struct Script {
    std::string label;
    std::vector<Command> commands;
};
struct RoomScripts {
    std::vector<Trigger> triggers;
    std::vector<Script> scripts;
};

std::mutex lock;
RoomScripts loaded;          // under lock
std::atomic<int> state { 0 }; // 0 none, 1 loading, 2 ready, 3 failed
long loadedZone = -1, loadedRoom = -1;
std::string loadedFrom;      // mod dir at load time
int selTrigger = -1, selScript = 0;
bool windowVisible;          // drawn this frame (the overlay shows then)

std::vector<int> hex_bytes(const char* s)
{
    std::vector<int> out;
    unsigned v;
    for (; s[0] && s[1] && sscanf(s, "%2x", &v) == 1; s += 2) {
        out.push_back((int)v);
    }
    return out;
}

void load(const PcEditorHost& host, long zone, long room)
{
    std::string tool = port_tool("scripttool.py");
    if (tool.empty()) {
        state = 3;
        return;
    }
    char where[32];
    snprintf(where, sizeof where, " lines %ld/%ld", zone, room);
    std::string cmd = "python3 " + shell_quoted(tool) + where;
    if (host.disc_path != nullptr) {
        cmd += " --disc " + shell_quoted(host.disc_path);
    }
    loadedFrom = builder_game_dir();
    if (!loadedFrom.empty()) {
        cmd += " --mod " + shell_quoted(loadedFrom + "/MAP");
    }
    cmd += " 2>/dev/null";
    loadedZone = zone;
    loadedRoom = room;
    selTrigger = -1;
    selScript = 0;
    state = 1;
    std::thread([cmd]() {
        FILE* p = popen(cmd.c_str(), "r");
        if (p == nullptr) {
            state = 3;
            return;
        }
        RoomScripts rs;
        char line[4096];
        while (fgets(line, sizeof line, p) != nullptr) {
            line[strcspn(line, "\n")] = 0;
            if (line[0] == 'T') {
                Trigger t {};
                sscanf(line + 2, "%d %d %d", &t.kinds, &t.script, &t.evt);
                rs.triggers.push_back(t);
            } else if (line[0] == 'K' && !rs.triggers.empty()) {
                Condition c {};
                int n = 0;
                sscanf(line + 2, "%d %n", &c.id, &n);
                const char* bar = strchr(line, '|');
                if (bar != nullptr) {
                    c.name = std::string((const char*)line + 2 + n, bar);
                    c.args = hex_bytes(bar + 1);
                }
                rs.triggers.back().conditions.push_back(c);
            } else if (line[0] == 'S') {
                rs.scripts.push_back({ line + 2, {} });
            } else if (line[0] == 'C' && !rs.scripts.empty()) {
                Command c {};
                char name[64] = {}, args[2048] = {};
                if (sscanf(line + 2, "%d %d %63s %2047s", &c.offset, &c.op, name, args) == 4) {
                    c.name = name;
                    c.args = strcmp(args, "-") == 0 ? "" : args;
                    rs.scripts.back().commands.push_back(c);
                }
            }
        }
        bool ok = pclose(p) == 0;
        {
            std::lock_guard<std::mutex> g(lock);
            loaded = std::move(rs);
        }
        state = ok ? 2 : 3;
    }).detach();
}

std::string kinds_text(int k)
{
    static const char* const names[] = { "the room loads", "Ashley steps", "Ashley interacts", "a defeat",
        "a timer", "Ashley idles" };
    std::string out;
    for (int b = 0; b < 6; ++b) {
        if (k & (1 << b)) {
            out += (out.empty() ? "" : " or ") + std::string(names[b]);
        }
    }
    return out.empty() ? "never" : out;
}

// Readable conditions (4DEA8.c requestEvent); the rest as raw bytes.
std::string condition_text(const Condition& c)
{
    const std::vector<int>& a = c.args;
    char b[160];
    auto u16 = [&](int i) { return a[i] | a[i + 1] << 8; };
    if (c.id == 1 && a.size() >= 2) {
        snprintf(b, sizeof b, "Ashley on tile %d, %d", a[0], a[1]);
    } else if (c.id == 2 && a.size() >= 4) {
        snprintf(b, sizeof b, "Ashley in tiles %d..%d, %d..%d", a[0], a[0] + a[2] - 1, a[1], a[1] + a[3] - 1);
    } else if (c.id == 3 && a.size() >= 3 && (a[0] >> 4) < 6) {
        static const char* const ops[] = { "<=", ">=", "=", "is not", "<", ">" };
        snprintf(b, sizeof b, "story flag %d %s %d", (a[0] & 0xF) << 6 | a[1] >> 2, ops[a[0] >> 4], a[2]);
    } else if (c.id == 8 && a.size() >= 2) {
        snprintf(b, sizeof b, "Ashley faces tile %d, %d and presses Cross", a[0], a[1]);
    } else if (c.id == 9) {
        snprintf(b, sizeof b, "Ashley stands still");
    } else if (c.id == 13 && a.size() >= 4) {
        snprintf(b, sizeof b, "actor %04x on tile %d, %d", u16(0), a[2], a[3]);
    } else if (c.id == 14 && a.size() >= 6) {
        snprintf(b, sizeof b, "actor %04x in tiles %d..%d, %d..%d", u16(0), a[2], a[2] + a[4] - 1, a[3],
            a[3] + a[5] - 1);
    } else if (c.id == 0xFE) {
        snprintf(b, sizeof b, "NOT (the next one)");
    } else {
        std::string hex;
        for (int v : a) {
            char h[4];
            snprintf(h, sizeof h, " %02x", v);
            hex += h;
        }
        snprintf(b, sizeof b, "%s:%s", c.name.c_str(), hex.c_str());
    }
    return b;
}

std::string target_text(const Trigger& t)
{
    char b[64];
    if (t.script >= 0) {
        snprintf(b, sizeof b, "runs Triggered script %d", t.script);
    } else {
        snprintf(b, sizeof b, "runs event file %d (EVT)", t.evt);
    }
    return b;
}

// Tile rectangle of a trigger's first place condition: x, z, w, h.
bool trigger_area(const Trigger& t, int r[4])
{
    for (const Condition& c : t.conditions) {
        const std::vector<int>& a = c.args;
        if ((c.id == 1 || c.id == 8) && a.size() >= 2) {
            r[0] = a[0], r[1] = a[1], r[2] = r[3] = 1;
            return true;
        }
        if (c.id == 2 && a.size() >= 4) {
            r[0] = a[0], r[1] = a[1], r[2] = a[2], r[3] = a[3];
            return true;
        }
    }
    return false;
}

} // namespace

void scripts_window(bool* show, const PcEditorHost& host)
{
    windowVisible = false;
    if (!*show) {
        return;
    }
    if (!ImGui::Begin(kScripts, show)) {
        ImGui::End();
        return;
    }
    windowVisible = true;
    long zone = -1, room = -1;
    if (!room_now(&zone, &room)) {
        empty_state("Start the game and enter a room to see its scripts.");
        ImGui::End();
        return;
    }
    if (state != 1 && (zone != loadedZone || room != loadedRoom || builder_game_dir() != loadedFrom)) {
        load(host, zone, room);
    }
    ImGui::Text("Room %ld/%ld", zone, room);
    ImGui::SameLine();
    if (ImGui::SmallButton("Reload")) {
        load(host, zone, room);
    }
    tooltip("Read the room's scripts again (the open mod's room file once built).");
    ImGui::SameLine();
    ImGui::TextDisabled(loadedFrom.empty() ? "(from your disc)" : "(from the open mod if it changes this room)");
    if (state == 1) {
        ImGui::TextDisabled("Reading...");
        ImGui::End();
        return;
    }
    if (state == 3) {
        empty_state("The scripts could not be read (port/tools/scripttool.py, python3).");
        ImGui::End();
        return;
    }
    std::lock_guard<std::mutex> g(lock);
    const RoomScripts& rs = loaded;
    static bool qaDone;
    if (!qaDone) { // QA: VS_EDITOR_SCRIPT_TRIGGER=N selects trigger N once loaded
        qaDone = true;
        if (const char* e = SDL_getenv("VS_EDITOR_SCRIPT_TRIGGER")) {
            selTrigger = atoi(e);
        }
    }

    float listW = SDL_min(ImGui::GetFontSize() * 22, ImGui::GetContentRegionAvail().x * 0.45f);
    ImGui::BeginChild("##list", ImVec2(listW, 0), ImGuiChildFlags_ResizeX | ImGuiChildFlags_Borders);
    ImGui::SeparatorText("Triggers");
    if (rs.triggers.empty()) {
        ImGui::TextDisabled("None in this room.");
    }
    for (size_t i = 0; i < rs.triggers.size(); ++i) {
        const Trigger& t = rs.triggers[i];
        char label[96];
        snprintf(label, sizeof label, "Trigger %d: when %s##t%d", (int)i, kinds_text(t.kinds).c_str(), (int)i);
        if (ImGui::Selectable(label, selTrigger == (int)i)) {
            selTrigger = (int)i;
            if (t.script >= 0) {
                for (size_t k = 0; k < rs.scripts.size(); ++k) {
                    char want[32];
                    snprintf(want, sizeof want, "Triggered script %d", t.script);
                    if (rs.scripts[k].label == want) {
                        selScript = (int)k;
                    }
                }
            }
        }
        ImGui::Indent();
        for (const Condition& c : t.conditions) {
            ImGui::TextDisabled("if %s", condition_text(c).c_str());
        }
        ImGui::TextDisabled("%s", target_text(t).c_str());
        ImGui::Unindent();
    }
    ImGui::SeparatorText("Scripts");
    for (size_t k = 0; k < rs.scripts.size(); ++k) {
        char label[96];
        snprintf(label, sizeof label, "%s (%d commands)##s%d", rs.scripts[k].label.c_str(),
            (int)rs.scripts[k].commands.size(), (int)k);
        if (ImGui::Selectable(label, selScript == (int)k)) {
            selScript = (int)k;
        }
    }
    tooltip("The entry script runs when the room loads; triggered scripts run from a trigger.");
    ImGui::EndChild();

    ImGui::SameLine();
    ImGui::BeginChild("##commands", ImVec2(0, 0), ImGuiChildFlags_Borders);
    if (selScript < 0 || selScript >= (int)rs.scripts.size()) {
        empty_state("This room has no scripts.");
    } else {
        const Script& sc = rs.scripts[selScript];
        ImGui::SeparatorText(sc.label.c_str());
        if (ImGui::BeginTable("##cmds", 3,
                ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit
                    | ImGuiTableFlags_Resizable)) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("At");
            ImGui::TableSetupColumn("Command");
            ImGui::TableSetupColumn("Settings (bytes)", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableHeadersRow();
            ImGuiListClipper clip;
            clip.Begin((int)sc.commands.size());
            while (clip.Step()) {
                for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
                    const Command& c = sc.commands[i];
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextDisabled("%04x", c.offset);
                    ImGui::TableNextColumn();
                    if (c.op < 0) {
                        ImGui::TextColored(ImVec4(1, 0.4f, 0.3f, 1), "not a command");
                    } else {
                        ImGui::Text("%s", c.name.c_str());
                        if (ImGui::IsItemHovered()) {
                            ImGui::SetTooltip("Command %02X", c.op);
                        }
                    }
                    ImGui::TableNextColumn();
                    std::string spaced;
                    for (size_t k = 0; k + 1 < c.args.size(); k += 2) {
                        spaced += (k ? " " : "") + c.args.substr(k, 2);
                    }
                    if (ImFont* f = mono_font()) {
                        ImGui::PushFont(f);
                    }
                    ImGui::TextUnformatted(spaced.c_str());
                    if (mono_font() != nullptr) {
                        ImGui::PopFont();
                    }
                }
            }
            ImGui::EndTable();
        }
    }
    ImGui::EndChild();
    ImGui::End();
}

void scripts_draw(const PcEditorHost& host, ImVec2 origin, ImVec2 size, int gameW, int gameH)
{
    if (!windowVisible || state != 2) {
        return;
    }
    long zone, room;
    if (!room_now(&zone, &room) || zone != loadedZone || room != loadedRoom) {
        return;
    }
    std::lock_guard<std::mutex> g(lock);
    float px = size.x / gameW, py = size.y / gameH;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y), true);
    for (size_t i = 0; i < loaded.triggers.size(); ++i) {
        int r[4];
        if (!trigger_area(loaded.triggers[i], r)) {
            continue;
        }
        bool sel = selTrigger == (int)i;
        ImU32 fill = sel ? IM_COL32(255, 200, 60, 110) : IM_COL32(200, 120, 255, 60);
        ImU32 edge = sel ? IM_COL32(255, 220, 90, 255) : IM_COL32(210, 150, 255, 200);
        for (int tz = r[1]; tz < r[1] + r[3]; ++tz) {
            for (int tx = r[0]; tx < r[0] + r[2]; ++tx) {
                int y = floor_height(tx, tz, 0);
                static const int cx[4] = { 0, 128, 128, 0 }, cz[4] = { 0, 0, 128, 128 };
                ImVec2 q[4];
                bool ok = true;
                for (int k = 0; k < 4 && ok; ++k) {
                    float sx, sy;
                    ok = scene_project(host, tx * 128 + cx[k], y, tz * 128 + cz[k], &sx, &sy);
                    q[k] = ImVec2(origin.x + sx * px, origin.y + sy * py);
                }
                if (ok) {
                    dl->AddQuadFilled(q[0], q[1], q[2], q[3], fill);
                    dl->AddQuad(q[0], q[1], q[2], q[3], edge, sel ? 2.0f : 1.0f);
                }
            }
        }
        float sx, sy;
        if (scene_project(host, r[0] * 128 + r[2] * 64, floor_height(r[0], r[1], 0), r[1] * 128 + r[3] * 64, &sx, &sy)) {
            char t[16];
            snprintf(t, sizeof t, "T%d", (int)i);
            dl->AddText(ImVec2(origin.x + sx * px - 6, origin.y + sy * py - 7), edge, t);
        }
    }
    dl->PopClipRect();
}

} // namespace ed
