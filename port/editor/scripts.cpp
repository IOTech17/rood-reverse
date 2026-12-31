// Scripts window: the room's event triggers and scripts. Commands' settings
// and the scripts' texts can be changed, commands, scripts, texts and
// triggers added, commands and triggers removed: the changes go in the open
// mod's recipe (builder.cpp).
//
// A room file holds three event parts (4DEA8.c loadMpdEventSections):
// triggers (when Ashley steps on a tile, interacts, ...), the entry script
// and up to 16 triggered scripts. port/tools/scripttool.py decodes them
// from the disc with the command table of the decompilation; this window
// shows the result with the mod's changes over it, and draws the trigger
// tiles over the Game panel.
//
// A trigger or a script can also start an event file (EVENT/0011.EVT): one
// script, loaded when it starts. The window opens those the same way.
#define IMGUI_DEFINE_MATH_OPERATORS
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "editor_internal.h"
#include "imgui.h"
#include "imgui_internal.h" // ImHashStr (QA: a list shown open)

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
    std::string title;           // in plain words
    std::string around;          // the parts and scenes a jump must stay in
    std::string editName, group; // empty: its settings cannot be changed
    std::vector<Setting> settings;
    bool locked = false; // steers the script: cannot be removed
    std::string steer;   // that, in words (empty: only a jump, or a plain command)
    std::vector<std::pair<int, std::string>> ways; // where it can go on: offset (-1: nowhere), label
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
    std::vector<Command> addable; // commands that can be added, with the settings they start with
};

std::mutex lock;
RoomScripts loaded;          // under lock
std::atomic<int> state { 0 }; // 0 none, 1 loading, 2 ready, 3 failed
long loadedZone = -1, loadedRoom = -1;

// The event files that hold a script (scripttool.py events), read once.
struct EventFile {
    int number, commands;
    std::string text;                      // its first words
    std::vector<std::pair<int, int>> from; // the rooms that start it; zone -1: the event file "room"
};
std::vector<EventFile> eventFiles;  // under lock
std::atomic<int> eventsState { 0 }; // 0 not asked, 1 loading, 2 ready, 3 failed
int openEvent = -1;                 // the event file shown instead of the room
char eventFilter[64];
int selTrigger = -1, selScript = 0;
int selCommand = -1;         // offset in the selected script
int selAdded = -1;           // an added command: its change's number (selCommand: the one after it)
int addChoice;               // RoomScripts::addable index
struct {
    int kind = 0, script = 0; // kind 0 step, 1 interact
    int tile[2] = {}, size[2] = { 1, 1 };
    bool once = true, still = true, flagOn = false;
    int flag = 0, op = 0, value = 0;
} form;                      // the trigger being made
const int kTriggersMax = 15; // in a room (4DEA8.c requestEvent)
const char* const kNewText = "|!0||f32|Your text";
int groupFilter;             // kGroups index
const char* const kGroups[] = { "", "actor", "camera", "flow", "text", "animation", "sound", "music",
    "effect", "other" };
const char* const kGroupNames[] = { "All commands", "Actors", "Camera", "Tests and jumps", "Texts", "Animations",
    "Sounds", "Music", "Effects", "Other" };
const char* const kTests[] = { "is at most", "is at least", "is", "is not", "is less than", "is more than",
    "has a bit of" };
const ImVec4 kChanged(0.95f, 0.75f, 0.35f, 1), kRemoved(0.85f, 0.45f, 0.4f, 1);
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
    char where[48];
    snprintf(where, sizeof where, zone == kEventFiles ? " lines event/%ld" : " lines %ld/%ld",
        zone == kEventFiles ? room : zone, room);
    std::string cmd = "python3 " + shell_quoted(tool) + where;
    if (host.disc_path != nullptr) {
        cmd += " --disc " + shell_quoted(host.disc_path);
    }
    cmd += " 2>/dev/null";
    loadedZone = zone;
    loadedRoom = room;
    selTrigger = -1;
    selScript = 0;
    selCommand = selAdded = -1;
    state = 1;
    std::thread([cmd]() {
        FILE* p = popen(cmd.c_str(), "r");
        if (p == nullptr) {
            state = 3;
            return;
        }
        RoomScripts rs;
        Command* last = nullptr; // the command the E, F and L lines tell of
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
            } else if (line[0] == 'E' && last != nullptr) {
                char name[64] = {}, group[32] = {};
                sscanf(line + 2, "%63s %31s", name, group);
                last->editName = name;
                last->group = group;
            } else if (line[0] == 'A') {
                char name[64] = {}, group[32] = {};
                sscanf(line + 2, "%63s %31s", name, group);
                Command c {};
                c.name = c.editName = name;
                c.group = group;
                rs.addable.push_back(c);
                last = &rs.addable.back();
            } else if (line[0] == 'N' && last != nullptr) {
                last->title = line + 2;
            } else if (line[0] == 'R' && last != nullptr) {
                last->around = line + 2;
            } else if (line[0] == 'Q' && last != nullptr) {
                last->steer = line + 2;
            } else if (line[0] == 'W' && last != nullptr) {
                int to = -1, n = 0;
                if (sscanf(line + 2, "%d %n", &to, &n) == 1) {
                    last->ways.push_back({ to, line + 2 + n });
                }
            } else if (line[0] == 'L' && last != nullptr) {
                last->locked = true;
            } else if (line[0] == 'F' && last != nullptr) {
                char key[32] = {};
                Setting st {};
                int n = 0;
                if (sscanf(line + 2, "%31s %d %d %d %n", key, &st.value, &st.min, &st.max, &n) == 4) {
                    st.key = key;
                    st.label = line + 2 + n;
                    last->settings.push_back(st);
                }
            } else if (line[0] == 'C' && !rs.scripts.empty()) {
                Command c {};
                char name[64] = {}, args[2048] = {};
                if (sscanf(line + 2, "%d %d %63s %2047s", &c.offset, &c.op, name, args) == 4) {
                    c.name = name;
                    c.args = strcmp(args, "-") == 0 ? "" : args;
                    rs.scripts.back().commands.push_back(c);
                    last = &rs.scripts.back().commands.back();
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

// A text's words, without its codes (|f96|) and line breaks.
std::string plain_words(const std::string& s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '|') {
            size_t end = s.find('|', i + 1);
            i = end == std::string::npos ? s.size() : end;
        } else if ((unsigned char)s[i] >= 0x20) {
            out += s[i];
        } else if (!out.empty() && out.back() != ' ') {
            out += ' ';
        }
    }
    return out;
}

void load_events(const PcEditorHost& host)
{
    std::string tool = port_tool("scripttool.py");
    if (eventsState != 0 || tool.empty()) {
        return;
    }
    std::string cmd = "python3 " + shell_quoted(tool) + " events";
    if (host.disc_path != nullptr) {
        cmd += " --disc " + shell_quoted(host.disc_path);
    }
    cmd += " 2>/dev/null";
    eventsState = 1;
    std::thread([cmd]() {
        FILE* p = popen(cmd.c_str(), "r");
        if (p == nullptr) {
            eventsState = 3;
            return;
        }
        std::vector<EventFile> all;
        char line[4096];
        while (fgets(line, sizeof line, p) != nullptr) {
            line[strcspn(line, "\n")] = 0;
            int a = 0, b = 0;
            if (sscanf(line, "V %d %d", &a, &b) == 2) {
                const char* q = strchr(line, '"');
                all.push_back({ a, b, q != nullptr ? plain_words(json_text(q)) : "", {} });
            } else if (sscanf(line, "B %d %d", &a, &b) == 2 && !all.empty()) {
                all.back().from.push_back({ a, b });
            }
        }
        bool ok = pclose(p) == 0;
        {
            std::lock_guard<std::mutex> g(lock);
            eventFiles = std::move(all);
        }
        eventsState = ok ? 2 : 3;
    }).detach();
}

std::string starter_text(const std::pair<int, int>& by)
{
    return by.first < 0 ? "event file " + std::to_string(by.second)
                        : "room " + std::to_string(by.first) + "/" + std::to_string(by.second);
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
        snprintf(b, sizeof b, "runs event file %d", t.evt);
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

// The game's own texts, then the mod's new ones.
int text_count(const Script& sc)
{
    int n = (int)sc.texts.size();
    while (script_text({ loadedZone, loadedRoom, sc.number, n }) != nullptr) {
        ++n;
    }
    return n;
}

std::string text_value(const Script& sc, int i)
{
    const std::string* t = script_text({ loadedZone, loadedRoom, sc.number, i });
    return t != nullptr ? *t : i < (int)sc.texts.size() ? sc.texts[i] : "";
}

// A new text has no text of the game's to go back to.
void text_change(const Script& sc, int i, const std::string& text)
{
    script_text_change({ loadedZone, loadedRoom, sc.number, i }, text, i < (int)sc.texts.size() ? sc.texts[i] : "\x01");
}

void text_drop(const Script& sc, int i)
{
    text_change(sc, i, i < (int)sc.texts.size() ? sc.texts[i] : "\x01");
}

// The room's script k: the game's own, then the mod's new ones.
Script script_at(int k)
{
    if (k < (int)loaded.scripts.size()) {
        return loaded.scripts[k];
    }
    std::vector<int> fresh = scripts_new(loadedZone, loadedRoom);
    int number = fresh[k - loaded.scripts.size()];
    Command end {};
    end.offset = 16;
    end.op = 0xFF;
    end.name = "endScene";
    end.title = "End of the scene";
    end.around = "-";
    end.locked = true;
    return { "New script " + std::to_string(number), number, { end }, {} };
}

// The numbers of the room's scripts, in script_at's order.
std::vector<int> script_numbers()
{
    std::vector<int> out;
    for (const Script& s : loaded.scripts) {
        out.push_back(s.number);
    }
    for (int n : scripts_new(loadedZone, loadedRoom)) {
        out.push_back(n);
    }
    return out;
}

const Command* addable(const std::string& name)
{
    for (const Command& c : loaded.addable) {
        if (c.editName == name) {
            return &c;
        }
    }
    return nullptr;
}

void add_command(const Script& sc, int before, const std::string& name, const std::map<std::string, int>& set)
{
    const Command* c = addable(name);
    if (c == nullptr) {
        return;
    }
    std::map<std::string, int> all;
    for (const Setting& s : c->settings) {
        auto it = set.find(s.key);
        all[s.key] = it != set.end() ? it->second : s.value;
    }
    script_add({ loadedZone, loadedRoom, sc.number, before }, name, all);
}

// A text in a box at the bottom of the screen, as the game's own checks show it.
void add_message(const Script& sc, int before, const std::string& text)
{
    int n = text_count(sc);
    text_change(sc, n, text);
    add_command(sc, before, "showUi", { { "on", 0 } });
    add_command(sc, before, "textBox", {});
    add_command(sc, before, "showText", { { "text", n } });
    add_command(sc, before, "waitFrames", { { "frames", 15 } });
    add_command(sc, before, "waitFramesOrButton", { { "frames", 45 } });
    add_command(sc, before, "closeText", {});
    add_command(sc, before, "closeTextAndWait", {});
    add_command(sc, before, "showUi", { { "on", 1 } });
}

// An added command as a row of the table: its settings over the first ones.
Command added_command(const ScriptAdded& a, int before)
{
    const Command* from = addable(a.command);
    Command c {};
    if (from != nullptr) {
        c = *from;
    }
    c.name = c.editName = a.command;
    c.title = c.title.empty() ? a.command : c.title;
    c.offset = before;
    for (Setting& s : c.settings) {
        auto it = a.settings.find(s.key);
        s.value = it != a.settings.end() ? it->second : s.value;
    }
    return c;
}

int value_of(const Script& sc, const Command& c, bool added, const char* key)
{
    for (const Setting& s : c.settings) {
        if (s.key == key) {
            return added ? s.value : setting_value(sc, c, s);
        }
    }
    return 0;
}

// What a test, a jump or another command that steers the script does, in
// words; "" for the rest.
std::string steer_text(const Script& sc, const Command& c, bool added)
{
    auto value = [&](const char* key) { return value_of(sc, c, added, key); };
    char b[128];
    if (c.editName == "ifFlag" || c.editName == "ifFlags") {
        bool two = c.editName == "ifFlags";
        snprintf(b, sizeof b, "if flag %d %s %s%d", value("flag"), kTests[SDL_clamp(value("test"), 0, 6)],
            two ? "flag " : "", value(two ? "other" : "value"));
    } else if (c.editName == "switchFlag") {
        snprintf(b, sizeof b, "choose by flag %d", value("flag"));
    } else if (c.editName == "ifSwitch") {
        snprintf(b, sizeof b, "if the chosen flag is %d", value("value"));
    } else if (c.editName == "setCounter") {
        snprintf(b, sizeof b, "counter %d = %d", value("counter"), value("times"));
    } else if (added && c.editName == "jump") {
        return "jump";
    } else if (added && c.editName == "mark") {
        snprintf(b, sizeof b, "mark %d", value("number"));
    } else {
        return c.steer;
    }
    return b;
}

std::string target_name(int to, int before)
{
    char b[32];
    snprintf(b, sizeof b, to < 0 ? "mark %d" : to == before ? "%04x, past what is added" : "%04x", to < 0 ? -to : to);
    return b;
}

// The settings of a command in words, else its bytes.
std::string command_text(const Script& sc, const Command& c, bool added)
{
    std::string out;
    int text = -1;
    if (c.group == "flow") {
        out = steer_text(sc, c, added);
        for (const Setting& s : c.settings) {
            if (s.key == "to") {
                std::string to = target_name(added ? s.value : setting_value(sc, c, s), added ? c.offset : -1);
                out = c.editName == "ifSwitch"           ? out + ": go to " + to
                    : c.editName.rfind("if", 0) == 0 ? out + ", else go to " + to
                                                     : "to " + to;
            }
        }
        return out;
    }
    for (const Setting& s : c.settings) {
        int v = added ? s.value : setting_value(sc, c, s);
        if (s.key == "actor" && (v == 0 || v == 0x1000)) {
            out += (out.empty() ? "" : ", ") + std::string("Ashley");
            continue;
        }
        out += (out.empty() ? "" : ", ") + s.key + " " + std::to_string(v);
        text = c.editName == "showText" && s.key == "text" ? v : text;
    }
    if (text >= 0 && text < text_count(sc)) {
        out = "text " + std::to_string(text) + ": " + text_value(sc, text);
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

// Settings that say a place, from where Ashley or the view is now.
std::map<std::string, int> place_now(const std::string& command, bool added)
{
    int eye[3], look[3], at[3], x, z;
    if (command == "viewPoint" || command == "cameraPoint") {
        if (camera_view(eye, look)) {
            const int* p = command == "viewPoint" ? look : eye;
            return { { "x", p[0] }, { "y", p[1] }, { "z", p[2] } };
        }
    } else if (command == "moveActorToTile" || command == "slideActorToTile" || command == "turnActorToTile") {
        if (ashley_tile(&x, &z)) {
            return { { "x", x }, { "z", z } };
        }
    } else if (!added && (command == "moveActor" || command == "slideActor" || command == "lookAtPoint")) {
        if (ashley_at(at)) {
            std::map<std::string, int> out { { "x", at[0] }, { "y", at[1] }, { "z", at[2] } };
            if (command != "lookAtPoint") {
                out["relative"] = 0;
            }
            return out;
        }
    }
    return {};
}

int free_mark(const Script& sc)
{
    int n = 1;
    for (const Command& c : sc.commands) {
        for (const ScriptAdded& a : script_added({ loadedZone, loadedRoom, sc.number, c.offset })) {
            auto it = a.settings.find("number");
            n = a.command == "mark" && it != a.settings.end() ? SDL_max(n, it->second + 1) : n;
        }
    }
    return SDL_min(n, 255);
}

// A command as "Add" puts it: at the place the view or Ashley is now.
void add_new(const Script& sc, int before, const std::string& name)
{
    std::map<std::string, int> set = place_now(name, true);
    const Command* c = addable(name);
    if (name == "mark") {
        set["number"] = free_mark(sc);
    }
    for (const Setting& s : c != nullptr ? c->settings : std::vector<Setting>()) {
        if (s.key == "to") {
            set["to"] = before;
        }
    }
    add_command(sc, before, name, set);
}

// Before the selected command: one of the addable commands, a message, or
// the view as it is now.
void add_ui(const Script& sc, int before)
{
    ImGui::SeparatorText("Add a command before this one");
    if (loaded.addable.empty()) {
        return;
    }
    addChoice = SDL_clamp(addChoice, 0, (int)loaded.addable.size() - 1);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 15);
    static bool openList = SDL_getenv("VS_EDITOR_SCRIPT_ADD") != nullptr; // QA
    if (openList) {
        ImGui::OpenPopup(ImHashStr("##ComboPopup", 0, ImGui::GetID("##add")));
        openList = false;
    }
    if (ImGui::BeginCombo("##add", loaded.addable[addChoice].title.c_str(), ImGuiComboFlags_HeightLarge)) {
        for (int g = 1; g < IM_ARRAYSIZE(kGroups); ++g) {
            ImGui::SeparatorText(kGroupNames[g]);
            for (size_t i = 0; i < loaded.addable.size(); ++i) {
                const Command& c = loaded.addable[i];
                if (c.group == kGroups[g] && ImGui::Selectable(c.title.c_str(), addChoice == (int)i)) {
                    addChoice = (int)i;
                }
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (ImGui::Button("Add")) {
        add_new(sc, before, loaded.addable[addChoice].editName);
    }
    tooltip("Puts the command just before the selected one, after those already added\n"
            "there. Then select it to set it. A test runs what is added after it only\n"
            "if it holds.");
    ImGui::SameLine();
    if (ImGui::Button("Add a message")) {
        add_message(sc, before, kNewText);
    }
    tooltip("A box with a new text, as the game shows for things Ashley checks:\n"
            "eight commands. Write the text under Texts.");
    ImGui::SameLine();
    if (ImGui::Button("Add this view")) {
        for (const char* name : { "viewPoint", "viewCut", "cameraPoint", "cameraCut" }) {
            add_new(sc, before, name);
        }
    }
    tooltip("The scene is seen from where the Game panel's view is now (turn on the free\n"
            "camera in the Display window to place it): four commands. The camera goes\n"
            "back to Ashley by itself when the script ends.");
}

// Where a test or a jump goes on: a later command, or an added mark. Both
// have to be in the same part of the script (Command::around).
bool target_ui(const Script& sc, const Command& c, int added, int* to)
{
    bool changed = false;
    auto entry = [&](int v, const std::string& label) {
        if (ImGui::Selectable(label.c_str(), v == *to)) {
            *to = v;
            changed = true;
        }
    };
    std::string around;
    for (const Command& o : sc.commands) {
        around = o.offset == c.offset ? o.around : around;
    }
    if (!ImGui::BeginCombo("##value", target_name(*to, added >= 0 ? c.offset : -1).c_str(), ImGuiComboFlags_HeightLarge)) {
        return false;
    }
    for (const Command& o : sc.commands) {
        if (o.offset < c.offset || o.around != around) {
            continue;
        }
        for (const ScriptAdded& a : script_added({ loadedZone, loadedRoom, sc.number, o.offset })) {
            auto n = a.settings.find("number");
            if (a.command == "mark" && n != a.settings.end()
                && (o.offset > c.offset || (added >= 0 && a.step > added))) {
                entry(-n->second, "Mark " + std::to_string(n->second));
            }
        }
        char at[32];
        snprintf(at, sizeof at, "%04x  ", o.offset);
        if (o.offset > c.offset) {
            entry(o.offset, at + o.title);
        } else if (added >= 0) {
            entry(o.offset, at + o.title + " (past what is added here)");
        }
    }
    ImGui::EndCombo();
    return changed;
}

// The actors in the room now, by the number a command names them with.
bool actor_ui(int* v)
{
    bool changed = false;
    ImGui::SameLine(0, ImGui::GetStyle().ItemInnerSpacing.x);
    if (!ImGui::BeginCombo("##actors", "", ImGuiComboFlags_NoPreview)) {
        tooltip("Pick one of the actors in the room now.");
        return false;
    }
    std::vector<SceneObject> all;
    scene_collect(all);
    for (const SceneObject& o : all) {
        int slot;
        size_t bracket = o.path.find('[');
        if (o.kind != SK_ACTOR || bracket == std::string::npos || sscanf(o.path.c_str() + bracket, "[%d]", &slot) != 1) {
            continue;
        }
        std::string label = o.label + "  (" + std::to_string(0x1000 | slot) + ")";
        if (ImGui::Selectable(label.c_str(), *v == (0x1000 | slot))) {
            *v = 0x1000 | slot;
            changed = true;
        }
    }
    ImGui::EndCombo();
    return changed;
}

void settings_ui(const Script& sc, const Command& c, int added)
{
    char title[128];
    snprintf(title, sizeof title, added >= 0 ? "%s, added before %04x" : "%s at %04x", c.title.c_str(), c.offset);
    ImGui::SeparatorText(title);
    ScriptPlace place { loadedZone, loadedRoom, sc.number, c.offset };
    if (added >= 0) {
        if (ImGui::Button("Take out")) {
            change_drop(added);
            selAdded = -1;
            return;
        }
        tooltip("Takes the added command out of the mod.");
        for (int by = -1; by <= 1; by += 2) {
            ImGui::SameLine();
            if (ImGui::Button(by < 0 ? "Earlier" : "Later")) {
                selAdded = script_added_move(added, by);
                return;
            }
            tooltip("Changes places with the added command next to it.");
        }
    } else if (script_removed(place)) {
        if (ImGui::Button("Put back")) {
            script_remove(place, c.editName, false);
        }
        tooltip("The game's command stays in the script.");
        add_ui(sc, c.offset);
        return;
    } else {
        ImGui::BeginDisabled(c.locked);
        if (ImGui::Button("Remove")) {
            char name[8];
            snprintf(name, sizeof name, "0x%02X", c.op);
            script_remove(place, c.editName.empty() ? name : c.editName, true);
        }
        ImGui::EndDisabled();
        tooltip(c.locked ? "This command steers the script (a jump, a loop, its end): it has to stay."
                         : "Takes the command out of the script. Later commands may count on it\n"
                           "(one that waits for a sound or an actor, say): try the scene after it.");
    }
    if (c.settings.empty()) {
        ImGui::TextDisabled(added >= 0 ? "This command has no settings." : "This command's settings cannot be changed yet.");
    }
    for (const Setting& s : c.settings) {
        int v = added >= 0 ? s.value : setting_value(sc, c, s);
        bool changed = added < 0 && v != s.value, edited;
        ImGui::PushID(s.key.c_str());
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8);
        if (s.key == "to") {
            edited = target_ui(sc, c, added, &v);
        } else if (s.key == "test") {
            edited = ImGui::Combo("##value", &v, kTests, s.max + 1);
        } else {
            edited = ImGui::InputInt("##value", &v, 1, 10);
        }
        char tip[64];
        snprintf(tip, sizeof tip, added >= 0 ? "%d to %d." : "%d to %d. The game's own: %d.", s.min, s.max, s.value);
        if (s.key == "to") {
            tooltip("A later command, or a mark added after this. Jumps never go back, so a\n"
                    "script cannot hang on them.");
        } else if (s.key != "test") {
            tooltip(tip);
        }
        if (s.key == "actor" || (s.key == "target" && c.group == "actor")) {
            edited = actor_ui(&v) || edited;
        }
        if (edited) {
            v = SDL_clamp(v, s.min, s.max);
            if (added >= 0) {
                script_added_set(added, s.key, v);
            } else {
                script_setting_change(place, c.editName, s.key, v, s.value);
            }
        }
        ImGui::SameLine();
        if (changed) {
            ImGui::TextColored(kChanged, "%s", s.label.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("Undo")) {
                script_setting_change(place, c.editName, s.key, s.value, s.value);
            }
            tooltip("Back to the game's own value.");
        } else {
            const char* label = s.label.c_str();
            if (s.key == "to") { // the way that jumps
                label = c.editName == "ifSwitch" ? "If so, go on at" : c.editName.rfind("if", 0) == 0 ? "Else go on at" : label;
            }
            ImGui::TextUnformatted(s.key == "test" ? "Test" : label);
        }
        ImGui::PopID();
    }
    std::map<std::string, int> now = place_now(c.editName, false);
    if (!now.empty()) {
        bool view = c.group == "camera";
        if (ImGui::Button(view ? "Take it from the view" : "Take Ashley's place")) {
            for (const Setting& s : c.settings) {
                auto it = now.find(s.key);
                if (it != now.end() && added >= 0) {
                    script_added_set(added, s.key, SDL_clamp(it->second, s.min, s.max));
                } else if (it != now.end()) {
                    script_setting_change(place, c.editName, s.key, SDL_clamp(it->second, s.min, s.max), s.value);
                }
            }
        }
        tooltip(view ? "Where the Game panel's view is now. Turn on the free camera in the\n"
                       "Display window to place it."
                     : "Where Ashley stands now.");
    }
    if (added < 0) {
        add_ui(sc, c.offset);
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
    int count = text_count(sc), own = (int)sc.texts.size();
    if (ImGui::SmallButton("Add a text")) {
        text_change(sc, count, kNewText);
    }
    tooltip("A new text for this script: a showText command shows it by its number.");
    for (int i = 0; i < count; ++i) {
        ImGui::PushID(i);
        std::string t = text_value(sc, i);
        bool changed = i >= own || t != sc.texts[i];
        if (changed) {
            ImGui::TextColored(kChanged, i >= own ? "Text %d (new)" : "Text %d (changed)", i);
        } else {
            ImGui::Text("Text %d", i);
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Add \xe2\x96\xbc")) {
            t += "\xe2\x96\xbc";
            text_change(sc, i, t);
        }
        tooltip("The arrow at the end of a text: the game waits for a button there.");
        if (changed && (i < own || i == count - 1)) { // new texts keep their numbers: the last goes first
            ImGui::SameLine();
            if (ImGui::SmallButton(i < own ? "Undo" : "Take out")) {
                text_drop(sc, i);
                ImGui::PopID();
                break;
            }
            tooltip(i < own ? "Back to the game's own text." : "Takes the new text out of the mod.");
        }
        int lines = 2;
        for (char ch : t) {
            lines += ch == '\n';
        }
        if (ImGui::InputTextMultiline("##text", &t[0], t.capacity() + 1,
                ImVec2(-1, ImGui::GetTextLineHeight() * lines + ImGui::GetStyle().FramePadding.y * 2),
                ImGuiInputTextFlags_CallbackResize, resize_string, &t)) {
            text_change(sc, i, t);
        }
        ImGui::PopID();
    }
}

void commands_ui(const Script& sc)
{
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
    ImGui::Combo("##group", &groupFilter, kGroupNames, IM_ARRAYSIZE(kGroupNames));
    tooltip("Show only the commands whose settings can be changed, by kind.");
    struct Row {
        Command c;
        int added; // its change's number; -1: the game's own
    };
    std::vector<Row> shown;
    Row selected { {}, -1 };
    bool any = false;
    for (const Command& c : sc.commands) {
        for (const ScriptAdded& a : script_added({ loadedZone, loadedRoom, sc.number, c.offset })) {
            shown.push_back({ added_command(a, c.offset), a.step });
        }
        shown.push_back({ c, -1 });
    }
    for (size_t i = shown.size(); i-- > 0;) {
        const Row& w = shown[i];
        if (w.c.offset == selCommand && w.added == selAdded) {
            selected = w;
            any = true;
        }
        if (groupFilter != 0 && w.c.group != kGroups[groupFilter]) {
            shown.erase(shown.begin() + i);
        }
    }
    // The selected command's settings: beside the table when there is room, else below it.
    ImVec2 room = ImGui::GetContentRegionAvail(), table(0, 0);
    bool beside = room.x > ImGui::GetFontSize() * 38;
    if (any && beside) {
        table.x = room.x * 0.45f;
    } else if (any) {
        int rows = SDL_max((int)selected.c.settings.size(), 1) + (selected.added >= 0 ? 1 : 3);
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
                const Command& c = shown[i].c;
                int added = shown[i].added;
                bool removed = added < 0 && script_removed({ loadedZone, loadedRoom, sc.number, c.offset });
                bool changed = added < 0 && !removed && command_changed(sc, c);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                char at[32];
                snprintf(at, sizeof at, added >= 0 ? "+##%d" : "%04x", added >= 0 ? added : c.offset);
                bool isSelected = selCommand == c.offset && selAdded == added;
                if (ImGui::Selectable(at, isSelected, ImGuiSelectableFlags_SpanAllColumns)) {
                    selCommand = isSelected ? -1 : c.offset;
                    selAdded = isSelected ? -1 : added;
                }
                ImGui::TableNextColumn();
                if (c.op < 0) {
                    ImGui::TextColored(ImVec4(1, 0.4f, 0.3f, 1), "not a command");
                } else if (removed) {
                    ImGui::TextColored(kRemoved, "%s (removed)", c.title.c_str());
                } else if (changed || added >= 0) {
                    ImGui::TextColored(kChanged, "%s", c.title.c_str());
                } else if (c.settings.empty()) {
                    ImGui::TextDisabled("%s", c.title.c_str());
                } else {
                    ImGui::TextUnformatted(c.title.c_str());
                }
                ImGui::TableNextColumn();
                std::string text = command_text(sc, c, added >= 0);
                bool bytes = c.settings.empty() && mono_font() != nullptr;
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
    if (any) {
        if (beside) {
            ImGui::SameLine();
        }
        ImGui::BeginChild("##settings");
        settings_ui(sc, selected.c, selected.added);
        ImGui::EndChild();
    }
}

// --- the chart ---------------------------------------------------------------

struct ChartRow {
    Command c;
    int added; // its change's number; -1: the game's own
};
struct ChartBox {
    int row; // of its first command, in the script with the mod's changes; -1: what starts the script
    std::vector<ChartRow> rows;
    std::vector<std::pair<int, std::string>> ways; // to a row
    int key;                                       // tells it from the others while the script is edited
};

float chartZoom = 1;
std::set<int> chartOpen; // boxes shown in full, by key
const int kChartRows = 8;

// The script cut at every place it jumps from or to. Boxes that only jump
// on, and those nothing leads to, are left out (lost: how many commands
// that hides).
std::vector<ChartBox> chart_boxes(const Script& sc, int* lost)
{
    std::vector<ChartRow> rows;
    std::map<int, int> first, own, marks; // offset -> row (first: with what is added before it), mark -> row
    for (const Command& c : sc.commands) {
        first[c.offset] = (int)rows.size();
        for (const ScriptAdded& a : script_added({ loadedZone, loadedRoom, sc.number, c.offset })) {
            rows.push_back({ added_command(a, c.offset), a.step });
            if (a.command == "mark") {
                marks[value_of(sc, rows.back().c, true, "number")] = (int)rows.size() - 1;
            }
        }
        own[c.offset] = (int)rows.size();
        rows.push_back({ c, -1 });
    }
    auto row_at = [](const std::map<int, int>& in, int k) {
        auto it = in.find(k);
        return it != in.end() ? it->second : -1;
    };
    std::set<int> starts { 0 };
    for (int i = 0; i < (int)rows.size(); ++i) {
        Command& c = rows[i].c;
        bool added = rows[i].added >= 0, aimed = false;
        int to = 0;
        for (const Setting& s : c.settings) {
            if (s.key == "to") {
                aimed = true;
                to = added ? s.value : setting_value(sc, c, s);
            }
        }
        if (added && aimed) {
            c.ways.clear();
            if (c.editName != "jump") {
                c.ways.push_back({ 0, "yes" });
            }
            c.ways.push_back({ 0, c.editName != "jump" ? "no" : "" });
        }
        for (auto& w : c.ways) {
            if (aimed && &w == &c.ways.back()) { // the way that jumps
                w.first = to < 0 ? row_at(marks, -to) : row_at(added && to == c.offset ? own : first, to);
            } else if (added) {
                w.first = i + 1;
            } else if (w.first >= 0) {
                w.first = row_at(first, w.first);
            }
            if (w.first >= 0) {
                starts.insert(w.first);
            }
        }
        if (!c.ways.empty()) {
            starts.insert(i + 1);
        }
        c.steer = steer_text(sc, c, added);
    }
    std::vector<ChartBox> all;
    std::map<int, int> at; // row -> box
    for (int i = 0; i < (int)rows.size(); ++i) {
        const Command& c = rows[i].c;
        if (starts.count(i) != 0) {
            if (!all.empty() && all.back().ways.empty()) {
                all.back().ways.push_back({ i, "" });
            }
            at[i] = (int)all.size();
            all.push_back({ i, {}, {}, c.offset * 256 + (rows[i].added >= 0 ? i - first[c.offset] : 255) });
        }
        if (rows[i].added >= 0 || command_changed(sc, c) || (c.name != "nop" && (c.ways.empty() || !c.steer.empty()))) {
            all.back().rows.push_back(rows[i]);
        }
        if (!c.ways.empty()) {
            all.back().ways = c.ways;
        }
    }
    auto through = [&](int row) { // past the boxes that only jump on
        for (size_t n = 0; n < all.size() && row >= 0; ++n) {
            auto it = at.find(row);
            if (it == at.end()) {
                return -1;
            }
            const ChartBox& b = all[it->second];
            if (!b.rows.empty() || b.ways.size() != 1) {
                break;
            }
            row = b.ways[0].first;
        }
        return row;
    };
    std::set<int> reached;
    std::vector<int> todo;
    if (!all.empty()) {
        todo.push_back(through(0));
    }
    while (!todo.empty()) {
        int row = todo.back();
        todo.pop_back();
        if (row < 0 || !reached.insert(row).second) {
            continue;
        }
        for (auto& w : all[at[row]].ways) {
            w.first = through(w.first);
            todo.push_back(w.first);
        }
    }
    std::vector<ChartBox> out;
    out.push_back({ -1, {}, {}, -1 });
    if (!all.empty()) {
        out[0].ways.push_back({ through(0), "" });
    }
    *lost = 0;
    for (ChartBox& b : all) {
        if (reached.count(b.row) != 0) {
            out.push_back(std::move(b));
        } else {
            *lost += (int)b.rows.size();
        }
    }
    return out;
}

// What starts the script: its triggers, the game's and the mod's.
std::vector<std::string> chart_start(const Script& sc)
{
    std::vector<std::string> out;
    if (loadedZone == kEventFiles) {
        for (const EventFile& e : eventFiles) {
            for (size_t i = 0; e.number == loadedRoom && i < e.from.size(); ++i) {
                out.push_back("Started by " + starter_text(e.from[i]));
            }
        }
        if (out.empty()) {
            out.push_back("No room or event file starts it");
        }
        return out;
    }
    if (sc.number < 0) {
        out.push_back("When the room loads");
    }
    for (size_t i = 0; i < loaded.triggers.size() && sc.number >= 0; ++i) {
        const Trigger& t = loaded.triggers[i];
        if (t.script == sc.number && !trigger_removed(loadedZone, loadedRoom, (int)i)) {
            out.push_back("Trigger " + std::to_string(i) + ": when " + kinds_text(t.kinds));
            for (const Condition& c : t.conditions) {
                out.push_back("  if " + condition_text(c));
            }
        }
    }
    for (const TriggerAdded& t : triggers_added(loadedZone, loadedRoom)) {
        if (sc.number >= 0 && t.script == sc.number) {
            out.push_back("New trigger: when " + t.text);
        }
    }
    if (out.empty()) {
        out.push_back("No trigger of this room starts it");
    }
    return out;
}

void chart_ui(const Script& sc)
{
    int lost = 0;
    std::vector<ChartBox> chart = chart_boxes(sc, &lost);
    std::vector<std::string> start = chart_start(sc);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8);
    int percent = (int)(chartZoom * 100 + 0.5f);
    if (ImGui::SliderInt("Zoom", &percent, 40, 150, "%d%%")) {
        chartZoom = percent / 100.0f;
    }
    tooltip("Ctrl + wheel over the chart does the same. Drag with the right or middle\n"
            "button to move the chart. Click a command to see and change its settings.");
    if (lost > 0) {
        ImGui::SameLine();
        ImGui::TextDisabled("%d commands nothing leads to are only in the Commands list.", lost);
    }

    const Command* selected = nullptr;
    Command selectedAdded {};
    for (const ChartBox& b : chart) {
        for (const ChartRow& r : b.rows) {
            if (r.c.offset == selCommand && r.added == selAdded) {
                selectedAdded = r.c;
                selected = &selectedAdded;
            }
        }
    }
    ImVec2 room = ImGui::GetContentRegionAvail(), area(0, 0);
    bool beside = room.x > ImGui::GetFontSize() * 45;
    if (selected != nullptr && beside) {
        area.x = room.x - ImGui::GetFontSize() * 20;
    } else if (selected != nullptr) {
        area.y = -room.y * 0.4f;
    }
    ImGui::BeginChild("##chart", area, 0, ImGuiWindowFlags_HorizontalScrollbar | ImGuiWindowFlags_NoMove);
    ImGuiIO& io = ImGui::GetIO();
    if (ImGui::IsWindowHovered() && io.KeyCtrl && io.MouseWheel != 0) {
        float was = chartZoom;
        chartZoom = SDL_clamp(chartZoom * (io.MouseWheel > 0 ? 1.1f : 1 / 1.1f), 0.4f, 1.5f);
        ImVec2 p = ImGui::GetMousePos() - ImGui::GetWindowPos(); // the place under the mouse stays there
        ImGui::SetScrollX((ImGui::GetScrollX() + p.x) * chartZoom / was - p.x);
        ImGui::SetScrollY((ImGui::GetScrollY() + p.y) * chartZoom / was - p.y);
    }
    static bool dragging;
    bool held = ImGui::IsMouseDown(ImGuiMouseButton_Right) || ImGui::IsMouseDown(ImGuiMouseButton_Middle);
    if (ImGui::IsWindowHovered()
        && (ImGui::IsMouseClicked(ImGuiMouseButton_Right) || ImGui::IsMouseClicked(ImGuiMouseButton_Middle))) {
        dragging = true;
    }
    dragging = dragging && held;
    if (dragging) {
        ImGui::SetScrollX(ImGui::GetScrollX() - io.MouseDelta.x);
        ImGui::SetScrollY(ImGui::GetScrollY() - io.MouseDelta.y);
    }

    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * chartZoom);
    float line = ImGui::GetTextLineHeight() * 1.2f, pad = line * 0.4f, widest = line * 20;
    struct Text {
        std::string text;
        ImU32 colour;
        const ChartRow* row; // nullptr: not a command
        bool more;
    };
    std::vector<std::vector<Text>> texts(chart.size());
    std::vector<FlowBox> boxes(chart.size());
    std::map<int, int> at;
    ImU32 plain = ImGui::GetColorU32(ImGuiCol_Text), dim = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    ImU32 blue = ImGui::GetColorU32(ImVec4(0.45f, 0.75f, 1.0f, 1));
    for (size_t i = 0; i < chart.size(); ++i) {
        const ChartBox& b = chart[i];
        at[b.row] = (int)i;
        if (b.row < 0) {
            for (const std::string& t : start) {
                texts[i].push_back({ t, plain, nullptr, false });
            }
        }
        bool open = chartOpen.count(b.key) != 0 || (int)b.rows.size() <= kChartRows;
        for (size_t k = 0; k < b.rows.size(); ++k) {
            const ChartRow& r = b.rows[k];
            bool steers = !r.c.steer.empty();
            // A long box shows its start, its changes and how it ends.
            bool removed = r.added < 0 && script_removed({ loadedZone, loadedRoom, sc.number, r.c.offset });
            bool changed = r.added >= 0 || (!removed && command_changed(sc, r.c));
            bool picked = r.c.offset == selCommand && r.added == selAdded;
            if (!open && (int)k >= kChartRows - 2 && r.c.ways.empty() && !removed && !changed && !picked) {
                continue;
            }
            std::string words = steers ? r.c.steer : r.c.title;
            if (!steers) {
                std::string more = command_text(sc, r.c, r.added >= 0);
                words += more.empty() || r.c.settings.empty() ? "" : "  " + more;
            }
            words = (r.added >= 0 ? "+ " : "") + words + (removed ? " (removed)" : "");
            texts[i].push_back({ words,
                removed          ? ImGui::GetColorU32(kRemoved)
                    : changed    ? ImGui::GetColorU32(kChanged)
                    : steers     ? blue
                    : r.c.settings.empty() ? dim
                                           : plain,
                &r, false });
        }
        int hidden = (int)b.rows.size() - (int)texts[i].size();
        if ((int)b.rows.size() > kChartRows && (open || hidden > 0)) {
            texts[i].push_back({ open ? "show less" : "... " + std::to_string(hidden) + " more", dim, nullptr, true });
        }
        float w = line * 6;
        for (const Text& t : texts[i]) {
            w = SDL_max(w, ImGui::CalcTextSize(t.text.c_str()).x);
        }
        boxes[i].size = ImVec2(SDL_min(w, widest) + pad * 2, line * SDL_max((int)texts[i].size(), 1) + pad * 2);
    }
    std::vector<FlowEdge> edges;
    std::vector<const std::string*> labels;
    for (size_t i = 0; i < chart.size(); ++i) {
        for (const auto& w : chart[i].ways) {
            if (w.first >= 0 && at.count(w.first) != 0) {
                edges.push_back({ (int)i, at[w.first], {} });
                labels.push_back(&w.second);
            }
        }
    }
    ImVec2 size = flow_layout(boxes, edges, line * 1.5f);
    ImVec2 origin = ImGui::GetCursorScreenPos() + ImVec2(pad, pad), clipFrom = ImGui::GetWindowPos(),
           clipTo = clipFrom + ImGui::GetWindowSize();
    if (size.x + pad * 2 < ImGui::GetContentRegionAvail().x) { // a small chart stands in the middle
        origin.x += (ImGui::GetContentRegionAvail().x - size.x) / 2 - pad;
    }
    static long shown[3] = { -1, -1, -1 };
    if (shown[0] != loadedZone || shown[1] != loadedRoom || shown[2] != sc.number) { // another script: from its start
        shown[0] = loadedZone;
        shown[1] = loadedRoom;
        shown[2] = sc.number;
        ImGui::SetScrollX(SDL_max(0.0f, boxes[0].at.x + boxes[0].size.x / 2 - ImGui::GetWindowWidth() / 2));
        ImGui::SetScrollY(0);
    }
    ImDrawList* draw = ImGui::GetWindowDrawList();
    int hovered = -1;
    for (size_t i = 0; i < boxes.size(); ++i) {
        ImVec2 a = origin + boxes[i].at;
        if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(a, a + boxes[i].size)) {
            hovered = (int)i;
        }
    }
    ImU32 lineColour = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    for (int pass = 0; pass < 2; ++pass) { // those of the box under the mouse on top
        for (size_t k = 0; k < edges.size(); ++k) {
            const FlowEdge& e = edges[k];
            bool lit = hovered >= 0 && (e.from == hovered || e.to == hovered);
            if (lit != (pass == 1)) {
                continue;
            }
            ImU32 colour = lit ? blue : lineColour;
            for (size_t i = 0; i < e.line.size(); ++i) {
                draw->PathLineTo(origin + e.line[i]);
            }
            draw->PathStroke(colour, lit ? 2.5f : 1.5f);
            ImVec2 tip = origin + e.line.back();
            float h = line * 0.3f;
            draw->AddTriangleFilled(tip, tip + ImVec2(-h * 0.7f, -h), tip + ImVec2(h * 0.7f, -h), colour);
            if (!labels[k]->empty()) {
                ImVec2 p = origin + e.line[0] + ImVec2(pad * 0.5f, 0);
                draw->AddRectFilled(p, p + ImGui::CalcTextSize(labels[k]->c_str()), ImGui::GetColorU32(ImGuiCol_WindowBg, 0.8f));
                draw->AddText(p, colour, labels[k]->c_str());
            }
        }
    }
    for (size_t i = 0; i < boxes.size(); ++i) {
        ImVec2 a = origin + boxes[i].at, b = a + boxes[i].size;
        if (b.x < clipFrom.x || b.y < clipFrom.y || a.x > clipTo.x || a.y > clipTo.y) {
            continue;
        }
        bool first = chart[i].row < 0;
        draw->AddRectFilled(a, b, ImGui::GetColorU32(first ? ImGuiCol_Header : ImGuiCol_FrameBg), pad);
        draw->AddRect(a, b, (int)i == hovered ? blue : ImGui::GetColorU32(ImGuiCol_Border), pad);
        ImGui::PushID((int)i);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0)); // rows end where the next one starts
        for (size_t k = 0; k < texts[i].size(); ++k) {
            const Text& t = texts[i][k];
            ImVec2 p(a.x + pad, a.y + pad + line * k);
            ImVec4 clip(a.x, a.y, b.x - pad * 0.5f, b.y);
            if (t.row != nullptr || t.more) {
                ImGui::SetCursorScreenPos(ImVec2(a.x, p.y));
                ImGui::PushID((int)k);
                bool isSelected = t.row != nullptr && t.row->c.offset == selCommand && t.row->added == selAdded;
                if (ImGui::Selectable("##row", isSelected, 0, ImVec2(boxes[i].size.x, line))) {
                    if (t.more) {
                        if (!chartOpen.insert(chart[i].key).second) {
                            chartOpen.erase(chart[i].key);
                        }
                    } else {
                        selCommand = isSelected ? -1 : t.row->c.offset;
                        selAdded = isSelected ? -1 : t.row->added;
                    }
                }
                if (t.row != nullptr && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                    ImGui::SetTooltip("%04x  %s", t.row->c.offset, t.text.c_str());
                }
                ImGui::PopID();
            }
            draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), p, t.colour, t.text.c_str(), nullptr, 0, &clip);
        }
        ImGui::PopStyleVar();
        ImGui::PopID();
    }
    ImGui::SetCursorScreenPos(ImGui::GetWindowPos() - ImVec2(ImGui::GetScrollX(), ImGui::GetScrollY()));
    ImGui::Dummy(size + ImVec2(pad * 4, pad * 4));
    ImGui::PopFont();
    ImGui::EndChild();
    if (selected != nullptr) {
        if (beside) {
            ImGui::SameLine();
        }
        ImGui::BeginChild("##settings");
        settings_ui(sc, *selected, selAdded);
        ImGui::EndChild();
    }
}

int free_script()
{
    std::vector<int> used = script_numbers();
    for (int n = 0; n < 16; ++n) {
        if (std::find(used.begin(), used.end(), n) == used.end()) {
            return n;
        }
    }
    return -1;
}

void new_script()
{
    int n = free_script();
    if (n >= 0) {
        script_new(loadedZone, loadedRoom, n, true);
        selScript = (int)script_numbers().size() - 1;
        selCommand = 16; // its end: what is added goes before it
        selAdded = -1;
    }
}

const char* const kCompare[] = { "=", "!=", "<", "<=", ">", ">=" };

void add_form_trigger()
{
    char b[320], place[80], flag[80] = "";
    if (form.kind == 1) {
        snprintf(place, sizeof place, "{\"facing\": [%d, %d]}", form.tile[0], form.tile[1]);
    } else {
        snprintf(place, sizeof place, "{\"area\": [%d, %d, %d, %d]}", form.tile[0], form.tile[1], form.size[0],
            form.size[1]);
    }
    if (form.flagOn) {
        snprintf(flag, sizeof flag, ", {\"flag\": %d, \"is\": \"%s\", \"value\": %d}", form.flag, kCompare[form.op],
            form.value);
    }
    snprintf(b, sizeof b, "{\"when\": \"%s\", \"run\": %d%s, \"if\": [%s%s%s]}", form.kind == 1 ? "interact" : "step",
        form.script, form.once ? ", \"once\": true" : "", place, flag,
        form.kind == 0 && form.still ? ", {\"stopped\": true}" : "");
    trigger_add(loadedZone, loadedRoom, b);
}

void trigger_form()
{
    static const char* const kinds[] = { "Ashley steps there", "Ashley presses Cross facing it" };
    ImGui::PushItemWidth(ImGui::GetFontSize() * 9);
    ImGui::Combo("When", &form.kind, kinds, 2);
    ImGui::InputInt2("Tile x, z", form.tile);
    tooltip("The purple tiles on the Game panel are the room's triggers.");
    ImGui::SameLine();
    if (ImGui::SmallButton("Ashley's")) {
        ashley_tile(&form.tile[0], &form.tile[1]);
    }
    tooltip("The tile Ashley stands on.");
    if (form.kind == 0) {
        ImGui::InputInt2("Tiles wide, deep", form.size);
    }
    for (int k = 0; k < 2; ++k) {
        form.tile[k] = SDL_clamp(form.tile[k], 0, 255);
        form.size[k] = SDL_clamp(form.size[k], 1, 255);
    }
    std::vector<int> numbers;
    for (int n : script_numbers()) {
        if (n >= 0) {
            numbers.push_back(n);
        }
    }
    if (!numbers.empty() && std::find(numbers.begin(), numbers.end(), form.script) == numbers.end()) {
        form.script = numbers.back();
    }
    if (ImGui::BeginCombo("Runs script", numbers.empty() ? "none yet" : std::to_string(form.script).c_str())) {
        for (int n : numbers) {
            if (ImGui::Selectable(std::to_string(n).c_str(), n == form.script)) {
                form.script = n;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::Checkbox("Once per visit", &form.once);
    tooltip("The script runs once, and again after Ashley left the room and came back.");
    if (form.kind == 0) {
        ImGui::SameLine();
        ImGui::Checkbox("When he stands still", &form.still);
    }
    ImGui::Checkbox("Only if story flag", &form.flagOn);
    if (form.flagOn) {
        ImGui::InputInt("Flag", &form.flag);
        ImGui::Combo("Is", &form.op, kCompare, IM_ARRAYSIZE(kCompare));
        ImGui::InputInt("Value", &form.value);
        form.flag = SDL_clamp(form.flag, 0, 1023);
        form.value = SDL_clamp(form.value, 0, 255);
    }
    ImGui::PopItemWidth();
    bool endless = form.kind == 0 && !form.once && !form.flagOn;
    ImGui::BeginDisabled(numbers.empty() || endless);
    if (ImGui::Button("Add this trigger")) {
        add_form_trigger();
    }
    ImGui::EndDisabled();
    if (numbers.empty()) {
        tooltip("The room has no triggered script: make one with New script below.");
    } else if (endless) {
        tooltip("Take \"Once per visit\" or a story flag the script changes: else the script\n"
                "starts again for as long as Ashley stands there.");
    } else {
        tooltip("It is asked before the room's own triggers.");
    }
}

// The room's triggers and scripts.
void room_list_ui(long zone, long room)
{
    const RoomScripts& rs = loaded;
    ImGui::SeparatorText("Triggers");
    std::vector<TriggerAdded> added = triggers_added(zone, room);
    std::vector<int> numbers = script_numbers();
    static bool openForm = SDL_getenv("VS_EDITOR_SCRIPT_FORM") != nullptr; // QA
    ImGui::SetNextItemOpen(openForm, ImGuiCond_Once);
    if (ImGui::TreeNode("Make a trigger")) {
        trigger_form();
        ImGui::TreePop();
    }
    if (rs.triggers.empty() && added.empty()) {
        ImGui::TextDisabled("None in this room.");
    }
    auto select_script = [&](int number) {
        for (size_t k = 0; k < numbers.size(); ++k) {
            if (numbers[k] == number) {
                selScript = (int)k;
                selCommand = selAdded = -1;
            }
        }
    };
    for (const TriggerAdded& t : added) {
        ImGui::PushID(t.step);
        if (ImGui::SmallButton("Take out")) {
            change_drop(t.step);
            ImGui::PopID();
            break; // the changes' numbers moved
        }
        tooltip("Takes the new trigger out of the mod.");
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, kChanged);
        if (ImGui::Selectable("New trigger")) {
            selTrigger = -1;
            select_script(t.script);
        }
        ImGui::PopStyleColor();
        ImGui::Indent();
        ImGui::PushTextWrapPos(0);
        ImGui::TextDisabled("when %s", t.text.c_str());
        ImGui::PopTextWrapPos();
        ImGui::TextDisabled("runs script %d", t.script);
        ImGui::Unindent();
        ImGui::PopID();
    }
    for (size_t i = 0; i < rs.triggers.size(); ++i) {
        const Trigger& t = rs.triggers[i];
        char label[96];
        bool gone = trigger_removed(zone, room, (int)i);
        snprintf(label, sizeof label, "Trigger %d%s: when %s##t%d", (int)i, gone ? " (removed)" : "",
            kinds_text(t.kinds).c_str(), (int)i);
        if (gone) {
            ImGui::PushStyleColor(ImGuiCol_Text, kRemoved);
        }
        bool clicked = ImGui::Selectable(label, selTrigger == (int)i);
        if (gone) {
            ImGui::PopStyleColor();
        }
        if (clicked) {
            selTrigger = (int)i;
            if (t.script >= 0) {
                select_script(t.script);
            }
        }
        ImGui::Indent();
        for (const Condition& c : t.conditions) {
            ImGui::TextDisabled("if %s", condition_text(c).c_str());
        }
        ImGui::TextDisabled("%s", target_text(t).c_str());
        if (t.script < 0) {
            ImGui::SameLine();
            ImGui::PushID((int)i);
            if (ImGui::SmallButton("Open")) {
                openEvent = t.evt;
            }
            ImGui::PopID();
        }
        if (selTrigger == (int)i) {
            if (ImGui::SmallButton(gone ? "Put back" : "Remove")) {
                trigger_remove(zone, room, (int)i, !gone);
            }
            tooltip(gone ? "The game's trigger stays in the room."
                         : "The room no longer has this trigger: what it starts (a scene, a door's\n"
                           "warp, a fight) no longer comes from it.");
        }
        ImGui::Unindent();
    }
    if ((int)(rs.triggers.size() + added.size()) >= kTriggersMax) {
        ImGui::TextDisabled("The game holds %d triggers in a room.", kTriggersMax);
    }
    ImGui::SeparatorText("Scripts");
    for (int k = 0; k < (int)numbers.size(); ++k) {
        bool fresh = k >= (int)rs.scripts.size();
        if (fresh) {
            ImGui::PushID(k);
            if (ImGui::SmallButton("Take out")) {
                script_new(zone, room, numbers[k], false);
                selCommand = selAdded = -1;
                ImGui::PopID();
                break;
            }
            tooltip("Takes the new script out of the mod, with the triggers that run it.");
            ImGui::PopID();
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, kChanged);
        }
        char label[96];
        if (fresh) {
            snprintf(label, sizeof label, "New script %d##s%d", numbers[k], k);
        } else {
            snprintf(label, sizeof label, "%s (%d commands)##s%d", rs.scripts[k].label.c_str(),
                (int)rs.scripts[k].commands.size(), k);
        }
        if (ImGui::Selectable(label, selScript == k)) {
            selScript = k;
            selCommand = fresh ? 16 : -1;
            selAdded = -1;
        }
        if (fresh) {
            ImGui::PopStyleColor();
        }
    }
    tooltip("The entry script runs when the room loads; triggered scripts run from a trigger.");
    ImGui::BeginDisabled(free_script() < 0);
    if (ImGui::Button("New script")) {
        new_script();
    }
    ImGui::EndDisabled();
    tooltip("An empty script for a new trigger (16 triggered scripts at most in a room).");
}

void event_row(const EventFile& e)
{
    std::string label = "Event file " + std::to_string(e.number) + (e.text.empty() ? "" : ": " + e.text);
    bool changed = false;
    for (const ScriptPlace& p : scripts_changed()) {
        changed |= p.zone == kEventFiles && p.room == e.number;
    }
    if (changed) {
        ImGui::PushStyleColor(ImGuiCol_Text, kChanged);
    }
    if (ImGui::Selectable((label + "##e" + std::to_string(e.number)).c_str(), openEvent == e.number)) {
        openEvent = e.number;
    }
    if (changed) {
        ImGui::PopStyleColor();
    }
    std::string by;
    for (const auto& f : e.from) {
        by += (by.empty() ? "Started by " : ", ") + starter_text(f);
    }
    tooltip((std::to_string(e.commands) + " commands. " + (by.empty() ? "No room or event file starts it" : by) + ".").c_str());
}

// The event files next to the one shown, or that this room starts, then all.
void events_ui(long zone, long room)
{
    ImGui::SeparatorText("Event files");
    tooltip("Longer scenes are files of their own, loaded when a trigger or a script starts them.");
    if (eventsState != 2) {
        ImGui::TextDisabled(eventsState == 3 ? "They could not be read." : "Reading...");
        return;
    }
    std::pair<int, int> here = openEvent >= 0 ? std::make_pair(-1, openEvent) : std::make_pair((int)zone, (int)room);
    bool any = false;
    for (const EventFile& e : eventFiles) {
        if (openEvent >= 0 && e.number == openEvent) {
            for (const auto& f : e.from) {
                if (f.first >= 0) {
                    ImGui::TextDisabled("Started by %s", starter_text(f).c_str());
                    continue;
                }
                for (const EventFile& o : eventFiles) {
                    if (o.number == f.second) {
                        ImGui::TextDisabled("Started by");
                        ImGui::SameLine();
                        ImGui::PushID("from");
                        event_row(o);
                        ImGui::PopID();
                    }
                }
            }
            if (e.from.empty()) {
                ImGui::TextDisabled("No room or event file starts it.");
            }
        }
    }
    for (const EventFile& e : eventFiles) {
        if (std::find(e.from.begin(), e.from.end(), here) != e.from.end()) {
            if (openEvent >= 0) {
                ImGui::TextDisabled("Goes on with");
                ImGui::SameLine();
            }
            ImGui::PushID("next");
            event_row(e);
            ImGui::PopID();
            any = true;
        }
    }
    if (!any && openEvent < 0) {
        ImGui::TextDisabled("This room starts none.");
    }
    static bool openAll = SDL_getenv("VS_EDITOR_SCRIPT_EVENTS") != nullptr; // QA
    ImGui::SetNextItemOpen(openAll, ImGuiCond_Once);
    if (ImGui::TreeNode("all", "All event files (%d)", (int)eventFiles.size())) {
        ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##filter", "number, room or words", eventFilter, sizeof eventFilter);
        for (const EventFile& e : eventFiles) {
            std::string all = std::to_string(e.number) + " " + e.text;
            for (const auto& f : e.from) {
                all += " " + starter_text(f);
            }
            if (SDL_strcasestr(all.c_str(), eventFilter) != nullptr) {
                event_row(e);
            }
        }
        ImGui::TreePop();
    }
    tooltip("The disc has 512 of these files; the others are empty.");
}

} // namespace

std::string script_title(const std::string& name)
{
    std::lock_guard<std::mutex> g(lock);
    if (const Command* c = addable(name)) {
        return c->title;
    }
    for (const Script& s : loaded.scripts) {
        for (const Command& c : s.commands) {
            char hex[8];
            snprintf(hex, sizeof hex, "0x%02X", c.op);
            if (c.editName == name || name == hex) {
                return c.title;
            }
        }
    }
    return name;
}

bool scripts_test_edit(const char* token)
{
    if (state != 2) {
        return false;
    }
    std::lock_guard<std::mutex> g(lock);
    char which[16] = {}, key[32] = {};
    int at = 0, v = 0, n = 0;
    if (strncmp(token, "triggeradd:", 11) == 0) {
        trigger_add(loadedZone, loadedRoom, token + 11);
        return true;
    }
    if (sscanf(token, "triggerform:%d:%d:%d:%d:%d", &form.kind, &form.tile[0], &form.tile[1], &form.flag, &form.op) == 5) {
        form.flagOn = true;
        form.script = free_script() - 1;
        add_form_trigger();
        return true;
    }
    if (sscanf(token, "scriptselect:%d:%d", &v, &at) == 2) { // the script's number (-1: entry), a command
        std::vector<int> numbers = script_numbers();
        for (size_t k = 0; k < numbers.size(); ++k) {
            selScript = numbers[k] == v ? (int)k : selScript;
        }
        selCommand = at;
        selAdded = -1;
        return true;
    }
    if (sscanf(token, "scriptevent:%d", &v) == 1) { // opens an event file (-1: back to the room)
        openEvent = v;
        state = 0; // the next tokens wait until it is read
        loadedZone = -1;
        return true;
    }
    if (strcmp(token, "scriptnew") == 0) {
        new_script();
        return true;
    }
    if (sscanf(token, "triggerremove:%d", &at) == 1) {
        trigger_remove(loadedZone, loadedRoom, at, !trigger_removed(loadedZone, loadedRoom, at));
        return true;
    }
    // scriptaddset:SCRIPT:BEFORE:N:KEY:VALUE, the Nth command added there
    int before = 0;
    if (sscanf(token, "scriptaddset:%15[^:]:%d:%d:%31[^:]:%d", which, &before, &at, key, &v) == 5) {
        int number = strcmp(which, "entry") == 0 ? -1 : atoi(which);
        std::vector<ScriptAdded> all = script_added({ loadedZone, loadedRoom, number, before });
        if (at < (int)all.size()) {
            script_added_set(all[at].step, key, v);
            selCommand = before;
            selAdded = all[at].step;
        }
        return true;
    }
    char what[16] = {};
    if (sscanf(token, "script%15[a-z]:%15[^:]:%d%n", what, which, &at, &n) == 3
        && (strcmp(what, "add") == 0 || strcmp(what, "remove") == 0 || strcmp(what, "message") == 0)) {
        for (int k = 0; k < (int)script_numbers().size(); ++k) {
            Script sc = script_at(k);
            if (sc.number != (strcmp(which, "entry") == 0 ? -1 : atoi(which))) {
                continue;
            }
            selScript = k;
            selCommand = at;
            selAdded = -1;
            const char* rest = token[n] == ':' ? token + n + 1 : "";
            ScriptPlace place { loadedZone, loadedRoom, sc.number, at };
            for (const Command& c : sc.commands) {
                if (c.offset != at) {
                    continue;
                }
                char hex[8];
                snprintf(hex, sizeof hex, "0x%02X", c.op);
                if (*what == 'a') {
                    add_new(sc, at, rest);
                } else if (*what == 'm') {
                    add_message(sc, at, rest);
                } else if (!c.locked) {
                    script_remove(place, c.editName.empty() ? hex : c.editName, !script_removed(place));
                }
            }
        }
        return true;
    }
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
    if (SDL_getenv("VS_EDITOR_SCRIPT_CHART") != nullptr) { // QA: the chart in a window of its own, large
        const ImGuiViewport* v = ImGui::GetMainViewport();
        ImGui::SetNextWindowDockID(0, ImGuiCond_Always);
        ImGui::SetNextWindowPos(v->WorkPos);
        ImGui::SetNextWindowSize(ImVec2(v->WorkSize.x * 0.78f, v->WorkSize.y));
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
    if (const char* e = SDL_getenv("VS_EDITOR_SCRIPT_ROOM")) { // QA: another room's scripts
        sscanf(e, "%ld/%ld", &zone, &room);
    }
    load_events(host);
    bool event = openEvent >= 0;
    long wantZone = event ? kEventFiles : zone, wantRoom = event ? openEvent : room;
    if (state != 1 && (wantZone != loadedZone || wantRoom != loadedRoom)) {
        load(host, wantZone, wantRoom);
    }
    if (event) {
        char back[48];
        snprintf(back, sizeof back, "Back to room %ld/%ld", zone, room);
        ImGui::Text("Event file %d", openEvent);
        ImGui::SameLine();
        if (ImGui::Button(back)) {
            openEvent = -1;
        }
    } else {
        ImGui::Text("Room %ld/%ld", zone, room);
    }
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
    static bool qaDone;
    if (!qaDone) { // QA: VS_EDITOR_SCRIPT_TRIGGER=N selects trigger N once loaded
        qaDone = true;
        if (const char* e = SDL_getenv("VS_EDITOR_SCRIPT_TRIGGER")) {
            selTrigger = atoi(e);
        }
    }

    float listW = SDL_min(ImGui::GetFontSize() * 22, ImGui::GetContentRegionAvail().x * 0.45f);
    ImGui::BeginChild("##list", ImVec2(listW, 0), ImGuiChildFlags_ResizeX | ImGuiChildFlags_Borders);
    if (!event) {
        room_list_ui(zone, room);
    }
    events_ui(zone, room);
    ImGui::EndChild();

    ImGui::SameLine();
    ImGui::BeginChild("##commands", ImVec2(0, 0), ImGuiChildFlags_Borders);
    if (selScript < 0 || selScript >= (int)script_numbers().size()) {
        empty_state("This room has no scripts.");
    } else {
        const Script sc = script_at(selScript);
        ImGui::SeparatorText(sc.label.c_str());
        if (ImGui::BeginTabBar("##script")) {
            if (ImGui::BeginTabItem("Commands")) {
                commands_ui(sc);
                ImGui::EndTabItem();
            }
            static bool openChart = SDL_getenv("VS_EDITOR_SCRIPT_CHART") != nullptr; // QA
            if (ImGui::BeginTabItem("Chart", nullptr, openChart ? ImGuiTabItemFlags_SetSelected : 0)) {
                chart_ui(sc);
                ImGui::EndTabItem();
            }
            char texts[32];
            snprintf(texts, sizeof texts, "Texts (%d)###texts", text_count(sc));
            static bool openTexts = SDL_getenv("VS_EDITOR_SCRIPT_TEXTS") != nullptr; // QA
            if (ImGui::BeginTabItem(texts, nullptr, openTexts ? ImGuiTabItemFlags_SetSelected : 0)) {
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
    std::vector<TriggerAdded> added = triggers_added(zone, room);
    for (size_t i = 0; i < loaded.triggers.size() + added.size(); ++i) {
        int r[4];
        bool fresh = i >= loaded.triggers.size();
        if (fresh) {
            memcpy(r, added[i - loaded.triggers.size()].area, sizeof r);
        }
        if (fresh ? r[2] == 0 : trigger_removed(zone, room, (int)i) || !trigger_area(loaded.triggers[i], r)) {
            continue;
        }
        bool sel = !fresh && selTrigger == (int)i;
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
            snprintf(t, sizeof t, fresh ? "New" : "T%d", (int)i);
            dl->AddText(ImVec2(origin.x + sx * px - 6, origin.y + sy * py - 7), edge, t);
        }
    }
    dl->PopClipRect();
}

} // namespace ed
