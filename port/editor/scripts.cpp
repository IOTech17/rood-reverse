// Scripts window: the room's event triggers and scripts. Settings of sound,
// music, effect, animation and text box commands, and the scripts' texts, can
// be changed: the changes go in the open mod's recipe (builder.cpp).
//
// A room file holds three event parts (4DEA8.c loadMpdEventSections):
// triggers (when Ashley steps on a tile, interacts, ...), the entry script
// and up to 16 triggered scripts. port/tools/scripttool.py decodes them
// from the disc with the command table of the decompilation; this window
// shows the result with the mod's changes over it, and draws the trigger
// tiles over the Game panel.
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
struct Setting {
    std::string key, label;
    int value, min, max;
};
struct Command {
    int offset, op;
    std::string name, args;
    std::string editName, group; // empty: its settings cannot be changed
    std::vector<Setting> settings;
};
struct Script {
    std::string label;
    int number; // -1: the entry script
    std::vector<Command> commands;
    std::vector<std::string> texts;
};
struct RoomScripts {
    std::vector<Trigger> triggers;
    std::vector<Script> scripts;
};

std::mutex lock;
RoomScripts loaded;          // under lock
std::atomic<int> state { 0 }; // 0 none, 1 loading, 2 ready, 3 failed
long loadedZone = -1, loadedRoom = -1;
int selTrigger = -1, selScript = 0;
int selCommand = -1;         // offset in the selected script
int groupFilter;             // kGroups index
const char* const kGroups[] = { "All commands", "sound", "music", "effect", "animation", "text" };
const ImVec4 kChanged(0.95f, 0.75f, 0.35f, 1);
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

// A JSON string as scripttool.py writes it (from its opening quote).
std::string json_text(const char* p)
{
    std::string out;
    for (++p; *p && *p != '"'; ++p) {
        if (*p == '\\' && p[1]) {
            ++p;
            out += *p == 'n' ? '\n' : *p == 'f' ? '\f' : *p;
        } else {
            out += *p;
        }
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
    cmd += " 2>/dev/null";
    loadedZone = zone;
    loadedRoom = room;
    selTrigger = -1;
    selScript = 0;
    selCommand = -1;
    state = 1;
    std::thread([cmd]() {
        FILE* p = popen(cmd.c_str(), "r");
        if (p == nullptr) {
            state = 3;
            return;
        }
        RoomScripts rs;
        char line[16384];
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
                int number = -1;
                sscanf(line + 2, "Triggered script %d", &number);
                rs.scripts.push_back({ line + 2, number, {}, {} });
            } else if (line[0] == 'X' && !rs.scripts.empty()) {
                const char* q = strchr(line, '"');
                rs.scripts.back().texts.push_back(q != nullptr ? json_text(q) : "");
            } else if (line[0] == 'E' && !rs.scripts.empty() && !rs.scripts.back().commands.empty()) {
                char name[64] = {}, group[32] = {};
                sscanf(line + 2, "%63s %31s", name, group);
                rs.scripts.back().commands.back().editName = name;
                rs.scripts.back().commands.back().group = group;
            } else if (line[0] == 'F' && !rs.scripts.empty() && !rs.scripts.back().commands.empty()) {
                char key[32] = {};
                Setting st {};
                int n = 0;
                if (sscanf(line + 2, "%31s %d %d %d %n", key, &st.value, &st.min, &st.max, &n) == 4) {
                    st.key = key;
                    st.label = line + 2 + n;
                    rs.scripts.back().commands.back().settings.push_back(st);
                }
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

int setting_value(const Script& sc, const Command& c, const Setting& s)
{
    const int* v = script_setting({ loadedZone, loadedRoom, sc.number, c.offset }, s.key);
    return v != nullptr ? *v : s.value;
}

bool command_changed(const Script& sc, const Command& c)
{
    for (const Setting& s : c.settings) {
        if (setting_value(sc, c, s) != s.value) {
            return true;
        }
    }
    return false;
}

const std::string& text_value(const Script& sc, int i)
{
    const std::string* t = script_text({ loadedZone, loadedRoom, sc.number, i });
    return t != nullptr ? *t : sc.texts[i];
}

// The settings of a command in words, else its bytes.
std::string command_text(const Script& sc, const Command& c)
{
    std::string out;
    for (const Setting& s : c.settings) {
        out += (out.empty() ? "" : ", ") + s.key + " " + std::to_string(setting_value(sc, c, s));
    }
    std::vector<int> a = hex_bytes(c.args.c_str());
    if (c.op == 0x11 && a.size() >= 2 && a[1] < (int)sc.texts.size()) { // showTextBox: box, text
        out = "text " + std::to_string(a[1]) + ": " + text_value(sc, a[1]);
        for (char& ch : out) {
            ch = (unsigned char)ch < 0x20 ? ' ' : ch;
        }
    }
    if (out.empty()) {
        for (size_t k = 0; k + 1 < c.args.size(); k += 2) {
            out += (k ? " " : "") + c.args.substr(k, 2);
        }
    }
    return out;
}

void settings_ui(const Script& sc, const Command& c)
{
    char title[96];
    snprintf(title, sizeof title, "%s at %04x", c.name.c_str(), c.offset);
    ImGui::SeparatorText(title);
    if (c.settings.empty()) {
        ImGui::TextDisabled("This command's settings cannot be changed yet.");
        return;
    }
    ScriptPlace place { loadedZone, loadedRoom, sc.number, c.offset };
    for (const Setting& s : c.settings) {
        int v = setting_value(sc, c, s);
        bool changed = v != s.value;
        ImGui::PushID(s.key.c_str());
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8);
        if (ImGui::InputInt("##value", &v, 1, 10)) {
            script_setting_change(place, c.editName, s.key, SDL_clamp(v, s.min, s.max), s.value);
        }
        char tip[64];
        snprintf(tip, sizeof tip, "%d to %d. The game's own: %d.", s.min, s.max, s.value);
        tooltip(tip);
        ImGui::SameLine();
        if (changed) {
            ImGui::TextColored(kChanged, "%s", s.label.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("Undo")) {
                script_setting_change(place, c.editName, s.key, s.value, s.value);
            }
            tooltip("Back to the game's own value.");
        } else {
            ImGui::TextUnformatted(s.label.c_str());
        }
        ImGui::PopID();
    }
}

int resize_string(ImGuiInputTextCallbackData* d)
{
    if (d->EventFlag == ImGuiInputTextFlags_CallbackResize) {
        std::string* s = (std::string*)d->UserData;
        s->resize(d->BufTextLen);
        d->Buf = &(*s)[0];
    }
    return 0;
}

void texts_ui(const Script& sc)
{
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("Keep codes such as |!0||f32| at the start: they set the speed and the place of the text.");
    ImGui::PopTextWrapPos();
    tooltip("|!0| shows the text at once (|!2|: slower)   |f0| to |f3| colour   |f4| centred\n"
            "|>12| moves right 12 pixels   |#0| a number the script gives   \xe2\x96\xbc waits for a button");
    for (size_t i = 0; i < sc.texts.size(); ++i) {
        ImGui::PushID((int)i);
        ScriptPlace place { loadedZone, loadedRoom, sc.number, (int)i };
        std::string t = text_value(sc, (int)i);
        bool changed = t != sc.texts[i];
        if (changed) {
            ImGui::TextColored(kChanged, "Text %d (changed)", (int)i);
        } else {
            ImGui::Text("Text %d", (int)i);
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Add \xe2\x96\xbc")) {
            t += "\xe2\x96\xbc";
            script_text_change(place, t, sc.texts[i]);
        }
        tooltip("The arrow at the end of a text: the game waits for a button there.");
        if (changed) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Undo")) {
                script_text_change(place, sc.texts[i], sc.texts[i]);
                t = sc.texts[i];
            }
            tooltip("Back to the game's own text.");
        }
        int lines = 2;
        for (char ch : t) {
            lines += ch == '\n';
        }
        if (ImGui::InputTextMultiline("##text", &t[0], t.capacity() + 1,
                ImVec2(-1, ImGui::GetTextLineHeight() * lines + ImGui::GetStyle().FramePadding.y * 2),
                ImGuiInputTextFlags_CallbackResize, resize_string, &t)) {
            script_text_change(place, t, sc.texts[i]);
        }
        ImGui::PopID();
    }
}

void commands_ui(const Script& sc)
{
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
    ImGui::Combo("##group", &groupFilter, kGroups, IM_ARRAYSIZE(kGroups));
    tooltip("Show only the commands whose settings can be changed, by kind.");
    std::vector<const Command*> shown;
    const Command* selected = nullptr;
    for (const Command& c : sc.commands) {
        if (groupFilter == 0 || c.group == kGroups[groupFilter]) {
            shown.push_back(&c);
        }
        if (c.offset == selCommand) {
            selected = &c;
        }
    }
    // The selected command's settings: beside the table when there is room, else below it.
    ImVec2 room = ImGui::GetContentRegionAvail(), table(0, 0);
    bool beside = room.x > ImGui::GetFontSize() * 38;
    if (selected != nullptr && beside) {
        table.x = room.x * 0.45f;
    } else if (selected != nullptr) {
        int rows = selected->settings.empty() ? 1 : (int)selected->settings.size();
        table.y = -SDL_min(ImGui::GetFrameHeightWithSpacing() * (1.2f + rows), room.y * 0.6f);
    }
    if (ImGui::BeginTable("##cmds", 3,
            ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit
                | ImGuiTableFlags_Resizable,
            table)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("At");
        ImGui::TableSetupColumn("Command");
        ImGui::TableSetupColumn("Settings", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        ImGuiListClipper clip;
        clip.Begin((int)shown.size());
        while (clip.Step()) {
            for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
                const Command& c = *shown[i];
                bool changed = command_changed(sc, c);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                char at[16];
                snprintf(at, sizeof at, "%04x", c.offset);
                if (ImGui::Selectable(at, selCommand == c.offset, ImGuiSelectableFlags_SpanAllColumns)) {
                    selCommand = selCommand == c.offset ? -1 : c.offset;
                }
                ImGui::TableNextColumn();
                if (c.op < 0) {
                    ImGui::TextColored(ImVec4(1, 0.4f, 0.3f, 1), "not a command");
                } else if (changed) {
                    ImGui::TextColored(kChanged, "%s", c.name.c_str());
                } else if (c.settings.empty()) {
                    ImGui::TextDisabled("%s", c.name.c_str());
                } else {
                    ImGui::TextUnformatted(c.name.c_str());
                }
                ImGui::TableNextColumn();
                std::string text = command_text(sc, c);
                bool bytes = c.settings.empty() && c.op != 0x11 && mono_font() != nullptr;
                if (bytes) {
                    ImGui::PushFont(mono_font());
                }
                ImGui::TextUnformatted(text.c_str());
                if (bytes) {
                    ImGui::PopFont();
                }
            }
        }
        ImGui::EndTable();
    }
    if (selected != nullptr) {
        if (beside) {
            ImGui::SameLine();
        }
        ImGui::BeginChild("##settings");
        settings_ui(sc, *selected);
        ImGui::EndChild();
    }
}

} // namespace

bool scripts_test_edit(const char* token)
{
    if (state != 2) {
        return false;
    }
    std::lock_guard<std::mutex> g(lock);
    char which[16] = {}, key[32] = {};
    int at = 0, v = 0, n = 0;
    bool text = strncmp(token, "scripttext:", 11) == 0;
    if (text ? sscanf(token, "scripttext:%15[^:]:%d:%n", which, &at, &n) != 2 || n == 0
             : sscanf(token, "scriptset:%15[^:]:%d:%31[^:]:%d", which, &at, key, &v) != 4) {
        SDL_Log("scripts test: cannot read %s", token);
        return true;
    }
    int number = strcmp(which, "entry") == 0 ? -1 : atoi(which);
    for (size_t k = 0; k < loaded.scripts.size(); ++k) {
        const Script& sc = loaded.scripts[k];
        if (sc.number != number) {
            continue;
        }
        ScriptPlace place { loadedZone, loadedRoom, number, at };
        if (text && at < (int)sc.texts.size()) {
            script_text_change(place, token + n, sc.texts[at]);
            selScript = (int)k;
            return true;
        }
        for (const Command& c : sc.commands) {
            for (const Setting& s : c.settings) {
                if (!text && c.offset == at && s.key == key) {
                    script_setting_change(place, c.editName, s.key, SDL_clamp(v, s.min, s.max), s.value);
                    selScript = (int)k;
                    selCommand = at;
                    return true;
                }
            }
        }
    }
    SDL_Log("scripts test: nothing to change for %s", token);
    return true;
}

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
    if (state != 1 && (zone != loadedZone || room != loadedRoom)) {
        load(host, zone, room);
    }
    ImGui::Text("Room %ld/%ld", zone, room);
    ImGui::SameLine();
    builder_apply_ui(host);
    ImGui::SameLine();
    builder_status(host);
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
                        selCommand = -1;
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
            selCommand = -1;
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
        if (ImGui::BeginTabBar("##script")) {
            if (ImGui::BeginTabItem("Commands")) {
                commands_ui(sc);
                ImGui::EndTabItem();
            }
            char texts[32];
            snprintf(texts, sizeof texts, "Texts (%d)###texts", (int)sc.texts.size());
            static bool openTexts = SDL_getenv("VS_EDITOR_SCRIPT_TEXTS") != nullptr; // QA
            if (!sc.texts.empty()
                && ImGui::BeginTabItem(texts, nullptr, openTexts ? ImGuiTabItemFlags_SetSelected : 0)) {
                texts_ui(sc);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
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
