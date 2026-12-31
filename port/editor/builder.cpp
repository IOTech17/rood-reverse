// Room builder: the current room's 3D objects and a mod recipe to change
// rooms with (port/tools/modbuild.py): remove an object, copy objects from
// any room, import a model of your own. The recipe (mod.json in the mod
// folder) holds no game data; Build makes the game files from the player's
// disc into the folder's "game" subfolder, and "Play with this mod" restarts
// the game with --mod on it; "Apply now" builds and reloads the room in
// place. User guide: port/editor/MODDING.md.
//
// The objects are read from the room the game loaded
// (vs_battle_roomData.geometrySection: count, 64-byte objects, meshes; see
// src/BATTLE/BATTLE.PRG/2EA3C.h) and the selected one is outlined on the
// Game panel with the game's camera.

#include "editor_internal.h"

#include "imgui.h"

#include <SDL3/SDL.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ed {

const char* const kBuilder = "Room builder";

namespace {

// --- the recipe ---------------------------------------------------------------

struct Step {
    int zone = 0, room = 0;    // the room it changes
    std::string kind;          // "remove", "copy", "model", "spawn-remove", "spawn-copy", "music", "door"
    int object = 0;            // remove
    int fromZone = 0, fromRoom = 0;
    std::vector<int> objects;  // copy
    std::string model;         // model: path (relative to the mod folder, or absolute)
    int spawn = 0, tileX = 0, tileZ = 0; // spawn-remove, spawn-copy (copies: to that tile)
    int music = 0;                       // music (zone = the zone)
    int door = 0, toZone = 0, toRoom = 0; // door: door index leads into room toZone/toRoom
    int chest = 0, lock = 0, key = 0;     // chest: its lock (0-3), key item
    int items[3][2] = {};                 // chest: [id, count] x 3 (id 0: empty)
    std::map<std::pair<int, int>, int> cells; // paint: sub-cell (x/32, z/32) -> world y, or kWall
    // chest equipment: slot name -> { zone, room, chest, catalogue slot index } (zone -1: empty)
    std::map<std::string, std::vector<int>> equip;
    int script = 0, scriptAt = 0;         // script-set, -remove, -add, -text, -new: -1 the entry script; the
                                          // command's offset, or the text's number. trigger-add: the script it
                                          // runs. trigger-remove: scriptAt is the trigger's number
    std::string command;                  // script-set, -remove, -add: the command's name in recipes
    std::map<std::string, int> settings;  // script-set, -add
    std::string text;                     // script-text; trigger-add: its recipe form (JSON)
    int at[3] = { 0, 0, 0 };   // copy, model: bottom centre
    std::string collision = "surface"; // copy, model: "surface", "solid", "none"
    int turn = 0;                      // copy, model: degrees, 0/90/180/270
};

const int kWall = 1 << 30; // a painted wall sub-cell

// Chest equipment slots (modbuild.py SLOTS; vs_Loot offsets, id at +4, id bytes).
struct EquipSlot {
    const char* name;
    const char* label;
    int offset, idBytes;
};
const EquipSlot kEquipSlots[] = { { "weapon", "Weapon", 0, 1 }, { "blade", "Blade", 172, 1 }, { "grip", "Grip", 220, 2 },
    { "shield", "Shield", 240, 1 }, { "armor1", "Armour", 368, 1 }, { "armor2", "Armour", 412, 1 },
    { "accessory", "Accessory", 456, 1 }, { "gem", "Gem", 500, 2 } };

bool same_kind(const std::string& a, const std::string& b)
{
    return a == b || (a.rfind("armor", 0) == 0 && b.rfind("armor", 0) == 0);
}

const char* const kCollisionModes[] = { "surface", "solid", "none" };
const char* const kCollisionLabels[] = { "Walk on its top, walls block", "Solid: a wall", "None: only seen" };
int collisionChoice; // the mode new pieces get
bool clearOnRemove;  // removals also clear the object's floor and walls
// Where new pieces go: Ashley's feet, or a spot picked on the Game panel.
bool spotOn;
int spot[3];
int pickTarget = -2; // waiting for a click: -1 the spot, >= 0 that change's place; -2 not
int lastAshleyY;     // the height a pick starts from
std::string selectTab; // QA tab:NAME: the room tab to show next frame

// Floor tab: the walk map drawn over the Game panel, painted with a brush.
bool floorTabOpen;     // the tab was drawn this frame
bool brushOn = true;   // clicks on the Game panel paint (markers hide)
int brushMode;         // 0 floor, 1 wall, 2 erase (back to the room's own)
int brushY;            // floor height painted (world y)
int brushSize = 1;     // sub-cells per side: 1, 2 or 4
long floorZone = -1, floorRoom = -1;

// The room's walk map in memory (vs_battle_roomData.collisionMapSection:
// header, 2 layers of u16 cells, 16-byte blocks of 4x4 heights; layer 0).
struct WalkMap {
    long w = 0, h = 0, unk4 = 0, unk6 = 0;
    uintptr_t cells = 0, blocks = 0;
    bool ok = false;
};

WalkMap walk_map()
{
    WalkMap m;
    const std::string path = "vs_battle_roomData.collisionMapSection*";
    Location loc;
    if (!resolve_path(path, &loc) || loc.addr == 0 || !read_num((path + ".width").c_str(), &m.w)
        || !read_num((path + ".height").c_str(), &m.h) || !read_num((path + ".unk4").c_str(), &m.unk4)
        || !read_num((path + ".unk6").c_str(), &m.unk6) || m.w <= 0 || m.h <= 0 || m.w > 128 || m.h > 128) {
        return m;
    }
    m.cells = loc.addr + loc.size;
    m.blocks = m.cells + (uintptr_t)m.unk6 * 4;
    m.ok = readable(m.cells, (size_t)(m.w * m.h * 2));
    return m;
}

// World y of a sub-cell of layer 0 (kWall for a wall); false outside.
bool sub_y(const WalkMap& m, int sx, int sz, int* y)
{
    int tx = sx >> 2, tz = sz >> 2;
    if (!m.ok || sx < 0 || sz < 0 || tx >= m.w || tz >= m.h) {
        return false;
    }
    uint16_t cell;
    memcpy(&cell, (const void*)(m.cells + (uintptr_t)(tz * m.w + tx) * 2), 2);
    uintptr_t at = m.blocks + (uintptr_t)(cell & 0x7FF) * 16 + (sz & 3) * 4 + (sx & 3);
    if (!readable(at, 1)) {
        return false;
    }
    int sub = *(const signed char*)at;
    int h = (sub + ((cell & 0xF800) >> 9)) & 0x7F;
    *y = h == 127 ? kWall : ((int)m.unk4 - h * 2) * 8;
    return true;
}



ImGuiTabItemFlags tab_flags(const char* name)
{
    if (selectTab == name) {
        selectTab.clear();
        return ImGuiTabItemFlags_SetSelected;
    }
    return 0;
}

std::vector<Step> steps;
std::string modDir;
char modDirEdit[512];
bool loaded, dirty;
std::string message;
bool messageBad;

void say(const std::string& text, bool bad = false)
{
    message = text;
    messageBad = bad;
}

std::string default_mod_dir()
{
    char* pref = SDL_GetPrefPath("rood-reverse", "vagrantstory");
    std::string d = pref != nullptr ? std::string(pref) + "mods/my-mod" : "my-mod";
    SDL_free(pref);
    return d;
}

bool make_dirs(const std::string& path)
{
    for (size_t i = 1; i <= path.size(); ++i) {
        if (i == path.size() || path[i] == '/') {
            std::string p = path.substr(0, i);
            if (mkdir(p.c_str(), 0755) != 0 && errno != EEXIST) {
                return false;
            }
        }
    }
    return true;
}

std::string json_string(const std::string& s)
{
    std::string out = "\"";
    for (char c : s) {
        if ((unsigned char)c < 0x20) { // a script text's new lines and pages
            char u[8];
            snprintf(u, sizeof u, "\\u%04x", c);
            out += c == '\n' ? "\\n" : u;
            continue;
        }
        if (c == '"' || c == '\\') {
            out += '\\';
        }
        out += c;
    }
    return out + "\"";
}

std::string settings_json(const std::map<std::string, int>& settings)
{
    std::string out;
    for (const auto& v : settings) {
        out += (out.empty() ? "" : ", ") + json_string(v.first) + ": " + std::to_string(v.second);
    }
    return "{" + out + "}";
}

// A "script-" change in its recipe form.
std::string script_json(const Step& s)
{
    std::string j = "{"; // an event file has only one script
    if (s.zone != kEventFiles) {
        j += "\"script\": " + (s.script < 0 ? std::string("\"entry\"") : std::to_string(s.script)) + ", ";
    }
    std::string at = std::to_string(s.scriptAt);
    if (s.kind == "script-text") {
        return j + "\"text\": " + at + ", \"to\": " + json_string(s.text) + "}";
    }
    if (s.kind == "script-new") {
        return j + "\"new\": true}";
    }
    if (s.kind == "script-add") {
        return j + "\"before\": " + at + ", \"add\": " + json_string(s.command) + ", \"set\": "
            + settings_json(s.settings) + "}";
    }
    return j + "\"at\": " + at + ", \"command\": " + json_string(s.command)
        + (s.kind == "script-remove" ? ", \"remove\": true}" : ", \"set\": " + settings_json(s.settings) + "}");
}

bool save_recipe()
{
    if (!make_dirs(modDir)) {
        say("Cannot create the folder " + modDir, true);
        return false;
    }
    std::vector<std::pair<int, int>> rooms;
    for (const Step& s : steps) {
        if (s.kind == "music" || s.zone == kEventFiles) {
            continue;
        }
        std::pair<int, int> r(s.zone, s.room);
        bool seen = false;
        for (auto& q : rooms) {
            seen |= q == r;
        }
        if (!seen) {
            rooms.push_back(r);
        }
    }
    std::string j = "{\"name\": \"Made with the Room builder\",\n \"rooms\": [";
    for (size_t ri = 0; ri < rooms.size(); ++ri) {
        char head[64];
        snprintf(head, sizeof head, "%s\n  {\"room\": \"%d/%d\"", ri ? "," : "", rooms[ri].first, rooms[ri].second);
        j += head;
        std::string removes, clears, adds, spawnRemoves, spawnCopies, doors, chests, paint, scripts, triggers;
        for (const Step& s : steps) {
            if (s.kind == "music" || s.zone != rooms[ri].first || s.room != rooms[ri].second) {
                continue;
            }
            char b[160];
            if (s.kind == "spawn-remove") {
                snprintf(b, sizeof b, "%s%d", spawnRemoves.empty() ? "" : ", ", s.spawn);
                spawnRemoves += b;
                continue;
            }
            if (s.kind == "trigger-remove" || s.kind == "trigger-add") {
                triggers += (triggers.empty() ? "\n    " : ",\n    ")
                    + (s.kind == "trigger-add" ? s.text : "{\"remove\": " + std::to_string(s.scriptAt) + "}");
                continue;
            }
            if (s.kind.rfind("script-", 0) == 0) {
                scripts += (scripts.empty() ? "\n    " : ",\n    ") + script_json(s);
                continue;
            }
            if (s.kind == "paint") {
                std::string walls, floors;
                for (const auto& c : s.cells) {
                    if (c.second == kWall) {
                        snprintf(b, sizeof b, "%s[%d, %d]", walls.empty() ? "" : ", ", c.first.first, c.first.second);
                        walls += b;
                    } else {
                        snprintf(b, sizeof b, "%s[%d, %d, %d]", floors.empty() ? "" : ", ", c.first.first,
                            c.first.second, c.second);
                        floors += b;
                    }
                }
                paint = "{\"walls\": [" + walls + "], \"floors\": [" + floors + "]}";
                continue;
            }
            if (s.kind == "chest") {
                static const char* const lockNames[] = { "none", "key", "magic", "locked" };
                snprintf(b, sizeof b, "%s{\"index\": %d, \"lock\": \"%s\", \"key\": %d, \"items\": [",
                    chests.empty() ? "" : ", ", s.chest, lockNames[s.lock & 3], s.key);
                chests += b;
                bool first = true;
                for (int k = 0; k < 3; ++k) {
                    if (s.items[k][0] > 0) {
                        snprintf(b, sizeof b, "%s[%d, %d]", first ? "" : ", ", s.items[k][0], s.items[k][1]);
                        chests += b;
                        first = false;
                    }
                }
                chests += "]";
                if (!s.equip.empty()) {
                    chests += ", \"equipment\": {";
                    bool firstSlot = true;
                    for (const auto& e : s.equip) {
                        chests += (firstSlot ? "\"" : ", \"") + e.first + "\": ";
                        firstSlot = false;
                        if (e.second[0] < 0) {
                            chests += "\"empty\"";
                        } else {
                            snprintf(b, sizeof b, "{\"from\": \"%d/%d\", \"chest\": %d, \"slot\": \"%s\"}", e.second[0],
                                e.second[1], e.second[2], kEquipSlots[e.second[3]].name);
                            chests += b;
                        }
                    }
                    chests += "}";
                }
                chests += "}";
                continue;
            }
            if (s.kind == "door") {
                snprintf(b, sizeof b, "%s{\"index\": %d, \"to\": \"%d/%d\"}", doors.empty() ? "" : ", ", s.door,
                    s.toZone, s.toRoom);
                doors += b;
                continue;
            }
            if (s.kind == "spawn-copy") {
                snprintf(b, sizeof b, "%s{\"index\": %d, \"from\": \"%d/%d\", \"x\": %d, \"z\": %d}",
                    spawnCopies.empty() ? "" : ", ", s.spawn, s.fromZone, s.fromRoom, s.tileX, s.tileZ);
                spawnCopies += b;
                continue;
            }
            if (s.kind == "remove") {
                std::string& list = s.collision == "clear" ? clears : removes;
                snprintf(b, sizeof b, "%s%d", list.empty() ? "" : ", ", s.object);
                list += b;
                continue;
            }
            std::string a = adds.empty() ? "\n    {" : ",\n    {";
            if (s.kind == "copy") {
                snprintf(b, sizeof b, "\"from\": \"%d/%d\", \"objects\": [", s.fromZone, s.fromRoom);
                a += b;
                for (size_t k = 0; k < s.objects.size(); ++k) {
                    a += (k ? ", " : "") + std::to_string(s.objects[k]);
                }
                a += "]";
            } else {
                a += "\"gltf\": " + json_string(s.model);
            }
            snprintf(b, sizeof b, ", \"at\": [%d, %d, %d]", s.at[0], s.at[1], s.at[2]);
            adds += a + b;
            if (s.collision != "surface") {
                adds += ", \"collision\": " + json_string(s.collision);
            }
            if (s.turn != 0) {
                adds += ", \"turn\": " + std::to_string(s.turn);
            }
            adds += "}";
        }
        if (!removes.empty()) {
            j += ", \"remove\": [" + removes + "]";
        }
        if (!clears.empty()) {
            j += ", \"clear\": [" + clears + "]";
        }
        if (!adds.empty()) {
            j += ", \"add\": [" + adds + "]";
        }
        if (!doors.empty()) {
            j += ",\n   \"doors\": [" + doors + "]";
        }
        if (!chests.empty()) {
            j += ",\n   \"chests\": [" + chests + "]";
        }
        if (!paint.empty()) {
            j += ",\n   \"paint\": " + paint;
        }
        if (!scripts.empty()) {
            j += ",\n   \"scripts\": [" + scripts + "]";
        }
        if (!triggers.empty()) {
            j += ",\n   \"triggers\": [" + triggers + "]";
        }
        if (!spawnRemoves.empty() || !spawnCopies.empty()) {
            j += ",\n   \"spawns\": {\"remove\": [" + spawnRemoves + "], \"copy\": [" + spawnCopies + "]}";
        }
        j += "}";
    }
    j += "\n ]";
    std::map<int, std::string> events; // event file -> its changes
    for (const Step& s : steps) {
        if (s.zone == kEventFiles) {
            std::string& e = events[s.room];
            e += (e.empty() ? "\n    " : ",\n    ") + script_json(s);
        }
    }
    std::string files;
    for (const auto& e : events) {
        files += (files.empty() ? "\n  {\"event\": " : ",\n  {\"event\": ") + std::to_string(e.first)
            + ",\n   \"scripts\": [" + e.second + "]}";
    }
    if (!files.empty()) {
        j += ",\n \"events\": [" + files + "\n ]";
    }
    std::string zones;
    for (const Step& s : steps) {
        if (s.kind == "music") {
            char b[80];
            snprintf(b, sizeof b, "%s{\"zone\": %d, \"music\": %d}", zones.empty() ? "" : ", ", s.zone, s.music);
            zones += b;
        }
    }
    if (!zones.empty()) {
        j += ",\n \"zones\": [" + zones + "]";
    }
    j += "}\n";
    std::string path = modDir + "/mod.json";
    FILE* f = fopen(path.c_str(), "w");
    if (f == nullptr) {
        say("Cannot write " + path, true);
        return false;
    }
    fputs(j.c_str(), f);
    fclose(f);
    dirty = false;
    return true;
}

// A small JSON reader, enough for mod.json.
struct Json {
    enum { NUL, NUM, STR, ARR, OBJ, BOOL } type = NUL;
    double num = 0; // BOOL: 0 or 1
    std::string str;
    std::vector<Json> items;
    std::vector<std::string> keys; // OBJ: items[i] is keys[i]'s value
    const Json* get(const char* k) const
    {
        for (size_t i = 0; i < keys.size(); ++i) {
            if (keys[i] == k) {
                return &items[i];
            }
        }
        return nullptr;
    }
};

bool parse(const char*& p, Json& out)
{
    while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') {
        ++p;
    }
    if (*p == '{' || *p == '[') {
        bool obj = *p++ == '{';
        out.type = obj ? Json::OBJ : Json::ARR;
        for (;;) {
            while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t' || *p == ',') {
                ++p;
            }
            if (*p == (obj ? '}' : ']')) {
                ++p;
                return true;
            }
            if (obj) {
                Json key;
                if (!parse(p, key) || key.type != Json::STR) {
                    return false;
                }
                while (*p == ' ' || *p == ':') {
                    ++p;
                }
                out.keys.push_back(key.str);
            }
            out.items.emplace_back();
            if (!parse(p, out.items.back())) {
                return false;
            }
        }
    }
    if (*p == '"') {
        out.type = Json::STR;
        for (++p; *p && *p != '"'; ++p) {
            if (*p == '\\' && p[1]) {
                ++p;
                unsigned u;
                if (*p == 'u' && sscanf(p + 1, "%4x", &u) == 1 && strnlen(p, 5) == 5) {
                    char utf8[5] = {};
                    SDL_UCS4ToUTF8(u, utf8);
                    out.str += utf8;
                    p += 4;
                    continue;
                }
                const char* esc = strchr("n\nt\tr\rf\fb\b", *p);
                out.str += esc != nullptr && *p >= 'a' ? esc[1] : *p;
                continue;
            }
            out.str += *p;
        }
        if (*p != '"') {
            return false;
        }
        ++p;
        return true;
    }
    if (strncmp(p, "true", 4) == 0 || strncmp(p, "false", 5) == 0) {
        out.type = Json::BOOL;
        out.num = *p == 't';
        p += *p == 't' ? 4 : 5;
        return true;
    }
    char* end;
    out.num = strtod(p, &end);
    if (end == p) {
        return false;
    }
    out.type = Json::NUM;
    p = end;
    return true;
}

bool room_of(const Json* j, int* z, int* r) { return j != nullptr && sscanf(j->str.c_str(), "%d/%d", z, r) == 2; }

// A value read by parse, written again.
std::string json_text(const Json& v)
{
    if (v.type == Json::STR) {
        return json_string(v.str);
    }
    if (v.type == Json::ARR || v.type == Json::OBJ) {
        std::string out;
        for (size_t i = 0; i < v.items.size(); ++i) {
            out += (i ? ", " : "") + (v.type == Json::OBJ ? json_string(v.keys[i]) + ": " : "") + json_text(v.items[i]);
        }
        return v.type == Json::OBJ ? "{" + out + "}" : "[" + out + "]";
    }
    return v.type == Json::BOOL ? (v.num != 0 ? "true" : "false")
        : v.type == Json::NUM   ? std::to_string((int)v.num)
                                : "null";
}

// A room's or an event file's "scripts".
void load_scripts(const Json& from, const Step& base)
{
    const Json* sc = from.get("scripts");
    if (sc == nullptr) {
        return;
    }
    for (const Json& c : sc->items) {
        const Json *which = c.get("script"), *at = c.get("at"), *command = c.get("command"), *set = c.get("set"),
                   *text = c.get("text"), *to = c.get("to"), *before = c.get("before"), *add = c.get("add"),
                   *rm = c.get("remove"), *fresh = c.get("new");
        Step s = base;
        if (which == nullptr && base.zone != kEventFiles) {
            continue;
        }
        s.script = which == nullptr || which->type == Json::STR ? -1 : (int)which->num;
        if (text != nullptr && to != nullptr) {
            s.kind = "script-text";
            s.scriptAt = (int)text->num;
            s.text = to->str;
        } else if (fresh != nullptr && fresh->num != 0) {
            s.kind = "script-new";
        } else if (at != nullptr && command != nullptr && rm != nullptr && rm->num != 0) {
            s.kind = "script-remove";
            s.scriptAt = (int)at->num;
            s.command = command->str;
        } else if (before != nullptr && add != nullptr) {
            s.kind = "script-add";
            s.scriptAt = (int)before->num;
            s.command = add->str;
        } else if (at != nullptr && command != nullptr && set != nullptr) {
            s.kind = "script-set";
            s.scriptAt = (int)at->num;
            s.command = command->str;
        } else {
            continue;
        }
        for (size_t k = 0; set != nullptr && k < set->keys.size(); ++k) {
            s.settings[set->keys[k]] = (int)set->items[k].num;
        }
        steps.push_back(s);
    }
}

void load_recipe()
{
    steps.clear();
    dirty = false;
    FILE* f = fopen((modDir + "/mod.json").c_str(), "r");
    if (f == nullptr) {
        return;
    }
    std::string text;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        text.append(buf, n);
    }
    fclose(f);
    Json root;
    const char* p = text.c_str();
    const Json* rooms;
    if (!parse(p, root) || ((rooms = root.get("rooms")) == nullptr && root.get("events") == nullptr)) {
        say("mod.json in this folder could not be read", true);
        return;
    }
    if (const Json* events = root.get("events")) {
        for (const Json& e : events->items) {
            if (const Json* n = e.get("event")) {
                Step base;
                base.zone = kEventFiles;
                base.room = (int)n->num;
                load_scripts(e, base);
            }
        }
    }
    static const Json none;
    for (const Json& room : (rooms != nullptr ? rooms : &none)->items) {
        Step base;
        if (!room_of(room.get("room"), &base.zone, &base.room)) {
            continue;
        }
        for (const char* key : { "remove", "clear" }) {
            if (const Json* rm = room.get(key)) {
                for (const Json& i : rm->items) {
                    Step s = base;
                    s.kind = "remove";
                    s.object = (int)i.num;
                    s.collision = key[0] == 'c' ? "clear" : "keep";
                    steps.push_back(s);
                }
            }
        }
        if (const Json* pt = room.get("paint")) {
            Step s = base;
            s.kind = "paint";
            if (const Json* w = pt->get("walls")) {
                for (const Json& c : w->items) {
                    if (c.items.size() >= 2) {
                        s.cells[{ (int)c.items[0].num, (int)c.items[1].num }] = kWall;
                    }
                }
            }
            if (const Json* f = pt->get("floors")) {
                for (const Json& c : f->items) {
                    if (c.items.size() >= 3) {
                        s.cells[{ (int)c.items[0].num, (int)c.items[1].num }] = (int)c.items[2].num;
                    }
                }
            }
            if (!s.cells.empty()) {
                steps.push_back(s);
            }
        }
        if (const Json* cs = room.get("chests")) {
            for (const Json& c : cs->items) {
                const Json* i = c.get("index");
                if (i == nullptr) {
                    continue;
                }
                Step s = base;
                s.kind = "chest";
                s.chest = (int)i->num;
                if (const Json* l = c.get("lock")) {
                    static const char* const lockNames[] = { "none", "key", "magic", "locked" };
                    for (int k = 0; k < 4; ++k) {
                        s.lock = l->str == lockNames[k] ? k : s.lock;
                    }
                }
                if (const Json* k = c.get("key")) {
                    s.key = (int)k->num;
                }
                if (const Json* eq = c.get("equipment")) {
                    for (size_t k = 0; k < eq->keys.size(); ++k) {
                        const Json& v = eq->items[k];
                        if (v.type == Json::STR) {
                            s.equip[eq->keys[k]] = { -1, 0, 0, 0 };
                            continue;
                        }
                        int fz = 0, fr = 0, slot = -1;
                        const Json* ch = v.get("chest");
                        std::string from = eq->keys[k];
                        if (const Json* sl = v.get("slot")) {
                            from = sl->str;
                        }
                        for (int q = 0; q < 8; ++q) {
                            slot = from == kEquipSlots[q].name ? q : slot;
                        }
                        if (room_of(v.get("from"), &fz, &fr) && slot >= 0) {
                            s.equip[eq->keys[k]] = { fz, fr, ch ? (int)ch->num : 0, slot };
                        }
                    }
                }
                if (const Json* it = c.get("items")) {
                    for (size_t k = 0; k < it->items.size() && k < 3; ++k) {
                        const Json& pair = it->items[k];
                        s.items[k][0] = pair.items.size() > 0 ? (int)pair.items[0].num : 0;
                        s.items[k][1] = pair.items.size() > 1 ? (int)pair.items[1].num : 1;
                    }
                }
                steps.push_back(s);
            }
        }
        load_scripts(room, base);
        if (const Json* ts = room.get("triggers")) {
            for (const Json& c : ts->items) {
                const Json *rm = c.get("remove"), *run = c.get("run");
                Step s = base;
                if (rm != nullptr) {
                    s.kind = "trigger-remove";
                    s.scriptAt = (int)rm->num;
                } else if (run != nullptr) {
                    s.kind = "trigger-add";
                    s.script = (int)run->num;
                    s.text = json_text(c);
                } else {
                    continue;
                }
                steps.push_back(s);
            }
        }
        if (const Json* ds = room.get("doors")) {
            for (const Json& d : ds->items) {
                const Json* i = d.get("index");
                Step s = base;
                s.kind = "door";
                if (i == nullptr || !room_of(d.get("to"), &s.toZone, &s.toRoom)) {
                    continue;
                }
                s.door = (int)i->num;
                steps.push_back(s);
            }
        }
        if (const Json* sp = room.get("spawns")) {
            if (const Json* rm = sp->get("remove")) {
                for (const Json& i : rm->items) {
                    Step s = base;
                    s.kind = "spawn-remove";
                    s.spawn = (int)i.num;
                    steps.push_back(s);
                }
            }
            if (const Json* cp = sp->get("copy")) {
                for (const Json& c : cp->items) {
                    Step s = base;
                    s.kind = "spawn-copy";
                    s.fromZone = s.zone;
                    s.fromRoom = s.room;
                    room_of(c.get("from"), &s.fromZone, &s.fromRoom);
                    const Json *i = c.get("index"), *x = c.get("x"), *z = c.get("z");
                    if (i == nullptr || x == nullptr || z == nullptr) {
                        continue;
                    }
                    s.spawn = (int)i->num;
                    s.tileX = (int)x->num;
                    s.tileZ = (int)z->num;
                    steps.push_back(s);
                }
            }
        }
        if (const Json* add = room.get("add")) {
            for (const Json& a : add->items) {
                Step s = base;
                if (const Json* g = a.get("gltf")) {
                    s.kind = "model";
                    s.model = g->str;
                } else if (room_of(a.get("from"), &s.fromZone, &s.fromRoom) && a.get("objects")) {
                    s.kind = "copy";
                    for (const Json& o : a.get("objects")->items) {
                        s.objects.push_back((int)o.num);
                    }
                } else {
                    continue;
                }
                if (const Json* c = a.get("collision")) {
                    s.collision = c->str;
                }
                if (const Json* t = a.get("turn")) {
                    s.turn = ((int)t->num / 90 % 4 + 4) % 4 * 90;
                }
                if (const Json* at = a.get("at")) {
                    for (int k = 0; k < 3 && k < (int)at->items.size(); ++k) {
                        s.at[k] = (int)at->items[k].num;
                    }
                }
                steps.push_back(s);
            }
        }
    }
    if (const Json* zones = root.get("zones")) {
        for (const Json& z : zones->items) {
            const Json *id = z.get("zone"), *m = z.get("music");
            if (id != nullptr && m != nullptr) {
                Step s;
                s.kind = "music";
                s.zone = (int)id->num;
                s.music = (int)m->num;
                steps.push_back(s);
            }
        }
    }
}

void open_folder(const std::string& dir)
{
    modDir = dir;
    snprintf(modDirEdit, sizeof modDirEdit, "%s", dir.c_str());
    load_recipe();
    loaded = true;
}

// --- building -----------------------------------------------------------------

std::mutex jobLock;
std::string jobLog;
std::atomic<int> jobState { 0 }; // 0 none, 1 running, 2 done, 3 failed
bool applyAfterBuild;              // "Apply now": reload the room once built

std::string quoted(const std::string& s)
{
    std::string out = "'";
    for (char c : s) {
        out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    }
    return out + "'";
}

std::string tool_path()
{
    if (const char* env = SDL_getenv("VS_MODBUILD")) {
        return env;
    }
    const char* base = SDL_GetBasePath();
    std::string b = base != nullptr ? base : "./";
    for (const char* rel : { "../port/tools/modbuild.py", "tools/modbuild.py", "../tools/modbuild.py" }) {
        if (access((b + rel).c_str(), R_OK) == 0) {
            return b + rel;
        }
    }
    return "";
}

void start_build(const PcEditorHost& host)
{
    if (jobState == 1 || !save_recipe()) {
        return;
    }
    std::string tool = tool_path();
    if (tool.empty()) {
        say("modbuild.py was not found next to the game (set VS_MODBUILD to its path)", true);
        return;
    }
    std::string out = modDir + "/game";
    for (const char* sub : { "/MAP", "/EVENT" }) { // files of an earlier build: some may be gone now
        std::string d = out + sub;
        if (SDL_PathInfo info; SDL_GetPathInfo(d.c_str(), &info)) {
            int count = 0;
            char** names = SDL_GlobDirectory(d.c_str(), "*", 0, &count);
            for (int i = 0; names != nullptr && i < count; ++i) {
                remove((d + "/" + names[i]).c_str());
            }
            SDL_free(names);
        }
    }
    std::string cmd = "python3 " + quoted(tool) + " build " + quoted(modDir + "/mod.json") + " " + quoted(out);
    if (host.disc_path != nullptr) {
        cmd += " --disc " + quoted(host.disc_path);
    }
    cmd += " 2>&1";
    jobState = 1;
    {
        std::lock_guard<std::mutex> g(jobLock);
        jobLog.clear();
    }
    // Detached: a std::thread still joinable when the library unloads at exit
    // aborts the game (std::terminate).
    std::thread([cmd]() {
        FILE* p = popen(cmd.c_str(), "r");
        if (p == nullptr) {
            jobState = 3;
            return;
        }
        char line[512];
        while (fgets(line, sizeof line, p) != nullptr) {
            std::lock_guard<std::mutex> g(jobLock);
            jobLog += line;
        }
        jobState = pclose(p) == 0 ? 2 : 3;
    }).detach();
}

// Equipment in the game's chests (modbuild.py equipment): loaded once, in
// the background, the first time the Chests tab shows.
struct EquipSource {
    int slot; // kEquipSlots index
    int zone, room, chest, id;
};
std::mutex equipLock;
std::vector<EquipSource> equipCatalogue;
std::atomic<int> equipState { 0 }; // 0 not asked, 1 loading, 2 ready, 3 failed

void load_equipment(const PcEditorHost& host)
{
    if (equipState != 0) {
        return;
    }
    std::string tool = tool_path();
    if (tool.empty()) {
        equipState = 3;
        return;
    }
    std::string cmd = "python3 " + quoted(tool) + " equipment";
    if (host.disc_path != nullptr) {
        cmd += " --disc " + quoted(host.disc_path);
    }
    cmd += " 2>/dev/null";
    equipState = 1;
    std::thread([cmd]() {
        FILE* p = popen(cmd.c_str(), "r");
        if (p == nullptr) {
            equipState = 3;
            return;
        }
        std::vector<EquipSource> list;
        char name[32];
        int z, r, c, id;
        while (fscanf(p, "%31s %d %d %d %d", name, &z, &r, &c, &id) == 5) {
            for (int k = 0; k < 8; ++k) {
                if (strcmp(name, kEquipSlots[k].name) == 0) {
                    list.push_back({ k, z, r, c, id });
                }
            }
        }
        bool ok = pclose(p) == 0 && !list.empty();
        {
            std::lock_guard<std::mutex> g(equipLock);
            equipCatalogue = list;
        }
        equipState = ok ? 2 : 3;
    }).detach();
}

// The game's kinds of enemies (modbuild.py enemies), loaded once in the
// background the first time the Enemies tab shows.
struct EnemySource {
    int zone, room, spawn, hp;
    std::string name;
};
std::mutex enemyLock;
std::vector<EnemySource> enemyCatalogue;
std::atomic<int> enemyState { 0 }; // as equipState

void load_enemies(const PcEditorHost& host)
{
    if (enemyState != 0) {
        return;
    }
    std::string tool = tool_path();
    if (tool.empty()) {
        enemyState = 3;
        return;
    }
    std::string cmd = "python3 " + quoted(tool) + " enemies";
    if (host.disc_path != nullptr) {
        cmd += " --disc " + quoted(host.disc_path);
    }
    cmd += " 2>/dev/null";
    enemyState = 1;
    std::thread([cmd]() {
        FILE* p = popen(cmd.c_str(), "r");
        if (p == nullptr) {
            enemyState = 3;
            return;
        }
        std::vector<EnemySource> list;
        char name[64];
        int z, r, i, hp;
        while (fscanf(p, "%d %d %d %d %63[^\n]", &z, &r, &i, &hp, name) == 5) {
            list.push_back({ z, r, i, hp, name });
        }
        bool ok = pclose(p) == 0 && !list.empty();
        std::sort(list.begin(), list.end(), [](const EnemySource& a, const EnemySource& b) {
            return a.name != b.name ? a.name < b.name : a.hp < b.hp;
        });
        {
            std::lock_guard<std::mutex> g(enemyLock);
            enemyCatalogue = list;
        }
        enemyState = ok ? 2 : 3;
    }).detach();
}

} // namespace

// Restarts the game with the same options but dropMod's --mod, and add. A
// save state would bring the old room and settings back: dropped too.
std::string restart_game(bool dropMod, const std::vector<std::string>& add)
{
    std::vector<std::string> args;
    FILE* f = fopen("/proc/self/cmdline", "rb");
    if (f != nullptr) {
        std::string a;
        int c;
        while ((c = fgetc(f)) != EOF) {
            if (c == 0) {
                args.push_back(a);
                a.clear();
            } else {
                a += (char)c;
            }
        }
        fclose(f);
    }
    std::vector<std::string> keep;
    for (size_t i = 0; i < args.size(); ++i) {
        int skip = (args[i] == "--mod" && dropMod) || args[i] == "--load-state" ? 1
            : args[i] == "--load-state-at" || args[i] == "--save-state-at" ? 2 : 0;
        if (skip > 0 && i + skip < args.size()) {
            i += skip;
            continue;
        }
        if (std::find(add.begin(), add.end(), args[i]) == add.end()) {
            keep.push_back(args[i]);
        }
    }
    if (keep.empty()) {
        keep.push_back("vagrantstory");
    }
    keep.insert(keep.end(), add.begin(), add.end());
    std::vector<char*> argv;
    for (std::string& s : keep) {
        argv.push_back(&s[0]);
    }
    argv.push_back(nullptr);
    SDL_unsetenv_unsafe("VS_EDITOR_BUILDER_TEST"); // QA: the restarted game must not run it again
    execv("/proc/self/exe", argv.data());
    return std::string("Could not restart the game: ") + strerror(errno);
}

namespace {

void restart_with_mod() { say(restart_game(true, { "--mod", modDir + "/game", "--editor" }), true); }

// --- the room's objects ---------------------------------------------------------

struct GeoObject {
    int flags = 0, polys = 0;
    int lo[3] = { 0, 0, 0 }, hi[3] = { 0, 0, 0 };
};

uintptr_t geometry(int* count)
{
    Location loc;
    if (!resolve_path("vs_battle_roomData.geometrySection*", &loc) || loc.addr == 0 || !readable(loc.addr, 4)) {
        return 0;
    }
    int n = *(const int*)loc.addr;
    if (n <= 0 || n > 255 || !readable(loc.addr, 4 + 64 * (size_t)n)) {
        return 0;
    }
    *count = n;
    return loc.addr;
}

// Calls f(corners, n) for each polygon of object i (world positions).
template <class F> bool polygons(uintptr_t base, int i, F f)
{
    const unsigned char* o = (const unsigned char*)base + 4 + 64 * i;
    int flags, pos[3];
    uint32_t mesh;
    memcpy(&flags, o, 2);
    flags &= 0xFFFF;
    memcpy(pos, o + 4, 12);
    memcpy(&mesh, o + 28, 4);
    uintptr_t m = base + mesh;
    if (!readable(m, 8)) {
        return false;
    }
    uint32_t tc = ((const uint32_t*)m)[0] & 0xFFFF, qc = ((const uint32_t*)m)[1] & 0xFFFF;
    if (!readable(m, 8 + tc * 32 + qc * 40)) {
        return false;
    }
    int scale = flags & 0x800 ? 1 : 8;
    const unsigned char* p = (const unsigned char*)m + 8;
    for (uint32_t k = 0; k < tc + qc; ++k) {
        bool quad = k >= tc;
        int16_t v0[3];
        memcpy(v0, p, 6);
        int c[4][3];
        const signed char* d = (const signed char*)p + 6;
        for (int a = 0; a < 3; ++a) {
            c[0][a] = v0[a] + pos[a];
            c[1][a] = v0[a] + d[a] * scale + pos[a];
            c[2][a] = v0[a] + d[3 + a] * scale + pos[a];
            c[3][a] = quad ? v0[a] + ((const signed char*)p)[0x20 + a] * scale + pos[a] : 0;
        }
        f(c, quad ? 4 : 3);
        p += quad ? 40 : 32;
    }
    return true;
}

GeoObject describe(uintptr_t base, int i)
{
    GeoObject g;
    memcpy(&g.flags, (const unsigned char*)base + 4 + 64 * i, 2);
    g.flags &= 0xFFFF;
    bool first = true;
    polygons(base, i, [&](int c[4][3], int n) {
        ++g.polys;
        for (int v = 0; v < n; ++v) {
            for (int a = 0; a < 3; ++a) {
                if (first || c[v][a] < g.lo[a]) {
                    g.lo[a] = c[v][a];
                }
                if (first || c[v][a] > g.hi[a]) {
                    g.hi[a] = c[v][a];
                }
            }
            first = false;
        }
    });
    return g;
}

int selected = -1, hovered = -1; // QA: VS_EDITOR_BUILDER_SELECT=N selects object N
long selZone = -1, selRoom = -1; // the room selected was picked in
int fromZone = 9, fromRoom = 0;
char fromObjects[64] = "";
char modelPath[512] = "";

bool current_room(long* z, long* r) { return read_num("vs_battle_spawnPoint.zndId", z) && read_num("vs_battle_spawnPoint.mpdId", r); }

std::vector<int> parse_list(const char* s)
{
    std::vector<int> out;
    const char* p = s;
    while (*p) {
        char* end;
        long a = strtol(p, &end, 10);
        if (end == p) {
            ++p;
            continue;
        }
        long b = a;
        p = end;
        if (*p == '-') {
            b = strtol(p + 1, &end, 10);
            p = end;
        }
        for (long i = a; i <= b && out.size() < 255; ++i) {
            out.push_back((int)i);
        }
    }
    return out;
}

bool is_removed(long z, long r, int i)
{
    for (const Step& s : steps) {
        if (s.kind == "remove" && s.zone == z && s.room == r && s.object == i) {
            return true;
        }
    }
    return false;
}

void add_step(const Step& in)
{
    Step s = in;
    if (s.kind == "copy" || s.kind == "model") {
        s.collision = kCollisionModes[collisionChoice];
    }
    // One change per chest, door and zone's music: a new one replaces it.
    for (size_t i = 0; i < steps.size(); ++i) {
        const Step& o = steps[i];
        if (o.kind == s.kind
            && ((s.kind == "chest" && o.zone == s.zone && o.room == s.room && o.chest == s.chest)
                || (s.kind == "door" && o.zone == s.zone && o.room == s.room && o.door == s.door)
                || (s.kind == "music" && o.zone == s.zone))) {
            steps.erase(steps.begin() + i);
            break;
        }
    }
    steps.push_back(s);
    dirty = true;
}

// Any enemy of the game, put on Ashley's tile.
void add_enemy_ui(const PcEditorHost& host, long zone, long room, bool havePlace, const int at[3])
{
    load_enemies(host);
    ImGui::SeparatorText("Add an enemy");
    if (enemyState == 1) {
        ImGui::TextDisabled("Reading the game's enemies...");
        return;
    }
    if (enemyState == 3) {
        ImGui::TextDisabled("The list of the game's enemies could not be read (modbuild.py).");
        return;
    }
    static ImGuiTextFilter filter;
    static int selected = -1;
    filter.Draw("Search##enemy", ImGui::GetFontSize() * 12);
    std::lock_guard<std::mutex> g(enemyLock);
    if (ImGui::BeginListBox("##enemies", ImVec2(-1, ImGui::GetTextLineHeightWithSpacing() * 8))) {
        for (int i = 0; i < (int)enemyCatalogue.size(); ++i) {
            const EnemySource& e = enemyCatalogue[i];
            char label[128];
            snprintf(label, sizeof label, "%s  (%d HP, room %d/%d)##%d", e.name.c_str(), e.hp, e.zone, e.room, i);
            if (filter.PassFilter(label) && ImGui::Selectable(label, selected == i)) {
                selected = selected == i ? -1 : i;
            }
        }
        ImGui::EndListBox();
    }
    ImGui::BeginDisabled(!havePlace || selected < 0 || selected >= (int)enemyCatalogue.size());
    if (ImGui::Button("Add at Ashley##enemy")) {
        const EnemySource& e = enemyCatalogue[selected];
        Step s;
        s.zone = (int)zone;
        s.room = (int)room;
        s.kind = "spawn-copy";
        s.fromZone = e.zone;
        s.fromRoom = e.room;
        s.spawn = e.spawn;
        s.tileX = at[0] / 128;
        s.tileZ = at[2] / 128;
        add_step(s);
        say("Added on Ashley's tile: " + e.name + ".");
    }
    ImGui::EndDisabled();
    tooltip("The enemy comes with its weapons, strength and drops, and is there each time the\n"
            "room loads. Bosses may count on scenes of their own room. A room holds up to 8\n"
            "enemies and actors, and about 5 different kinds: Build says when it is too much.");
}

Step* paint_step(long zone, long room, bool create)
{
    for (Step& st : steps) {
        if (st.kind == "paint" && st.zone == zone && st.room == room) {
            return &st;
        }
    }
    if (!create) {
        return nullptr;
    }
    Step s;
    s.kind = "paint";
    s.zone = (int)zone;
    s.room = (int)room;
    steps.push_back(s);
    return &steps.back();
}

void paint_at(long zone, long room, int sx, int sz)
{
    Step* st = paint_step(zone, room, brushMode != 2);
    if (st == nullptr) {
        return;
    }
    int x0 = brushSize == 1 ? sx : sx - brushSize / 2, z0 = brushSize == 1 ? sz : sz - brushSize / 2;
    for (int dz = 0; dz < brushSize; ++dz) {
        for (int dx = 0; dx < brushSize; ++dx) {
            std::pair<int, int> k(x0 + dx, z0 + dz);
            if (k.first < 0 || k.second < 0) {
                continue;
            }
            if (brushMode == 2) {
                st->cells.erase(k);
            } else {
                st->cells[k] = brushMode == 1 ? kWall : brushY;
            }
        }
    }
    if (st->cells.empty()) {
        for (size_t i = 0; i < steps.size(); ++i) {
            if (&steps[i] == st) {
                steps.erase(steps.begin() + i);
                break;
            }
        }
    }
    dirty = true;
}

// An added trigger in words, and its tiles (w 0: none).
std::string trigger_words(const std::string& json, int area[4])
{
    static const char* const ops[][2] = { { "=", "is" }, { "!=", "is not" } };
    Json t;
    const char* p = json.c_str();
    memset(area, 0, 4 * sizeof *area);
    if (!parse(p, t)) {
        return "?";
    }
    const Json *when = t.get("when"), *once = t.get("once"), *conds = t.get("if");
    std::string out = when != nullptr && when->str == "interact" ? "Ashley presses Cross" : "Ashley steps";
    for (size_t i = 0; conds != nullptr && i < conds->items.size(); ++i) {
        const Json& c = conds->items[i];
        const Json* no = c.get("not");
        bool isNot = no != nullptr && no->num != 0;
        char b[96] = "";
        for (const char* k : { "tile", "area", "facing" }) {
            const Json* a = c.get(k);
            if (a == nullptr || a->items.size() < 2) {
                continue;
            }
            int r[4] = { 0, 0, 1, 1 };
            for (size_t n = 0; n < a->items.size() && n < 4; ++n) {
                r[n] = (int)a->items[n].num;
            }
            snprintf(b, sizeof b, *k == 'f' ? "facing tile %d, %d" : r[2] * r[3] == 1 ? "on tile %d, %d"
                    : "on tiles %d, %d (%d by %d)", r[0], r[1], r[2], r[3]);
            if (area[2] == 0 && !isNot) {
                memcpy(area, r, sizeof r);
            }
        }
        if (const Json* f = c.get("flag")) {
            const Json *is = c.get("is"), *v = c.get("value");
            std::string op = is != nullptr ? is->str : "=";
            for (const auto& o : ops) {
                op = op == o[0] ? o[1] : op;
            }
            snprintf(b, sizeof b, "story flag %d %s %d", (int)f->num, op.c_str(), v != nullptr ? (int)v->num : 0);
        } else if (c.get("stopped") != nullptr) {
            snprintf(b, sizeof b, "standing still");
        } else if (const Json* item = c.get("item")) {
            snprintf(b, sizeof b, "has item %d", (int)item->num);
        }
        out += std::string(i ? ", " : " ") + (isNot ? "NOT " : "") + (b[0] ? b : json_text(c).c_str());
    }
    return out + (once != nullptr && once->num != 0 ? ", once per visit" : "");
}

std::string step_text(const Step& s)
{
    char b[600];
    if (s.kind == "music") {
        snprintf(b, sizeof b, "Zone %d: music %d", s.zone, s.music);
        return b;
    } else if (s.kind == "paint") {
        snprintf(b, sizeof b, "Room %d/%d: walk map painted, %d sub-cells", s.zone, s.room, (int)s.cells.size());
        return b;
    } else if (s.kind == "trigger-remove") {
        snprintf(b, sizeof b, "Room %d/%d: remove trigger %d", s.zone, s.room, s.scriptAt);
        return b;
    } else if (s.kind == "trigger-add") {
        int area[4];
        snprintf(b, sizeof b, "Room %d/%d: new trigger for script %d: when ", s.zone, s.room, s.script);
        return b + trigger_words(s.text, area);
    } else if (s.kind.rfind("script-", 0) == 0) {
        bool file = s.zone == kEventFiles;
        std::string out = file ? "script" : s.script < 0 ? "entry script" : "script " + std::to_string(s.script);
        if (s.kind == "script-new") {
            out = "new " + out;
        } else if (s.kind == "script-remove") {
            snprintf(b, sizeof b, ", remove \"%s\" at %04x", script_title(s.command).c_str(), s.scriptAt);
            out += b;
        } else if (s.kind == "script-text") {
            out += ", text " + std::to_string(s.scriptAt) + ": " + s.text;
            for (char& c : out) {
                c = (unsigned char)c < 0x20 ? ' ' : c;
            }
        } else {
            out += (s.kind == "script-add" ? ", add \"" : ", \"") + script_title(s.command) + "\"" + (s.settings.empty() ? "" : ":");
            for (const auto& v : s.settings) {
                out += " " + v.first + " " + std::to_string(v.second);
            }
        }
        snprintf(b, sizeof b, file ? "Event file %d: " : "Room %d/%d: ", file ? s.room : s.zone, s.room);
        return b + out;
    } else if (s.kind == "chest") {
        int n = 0;
        for (const auto& it : s.items) {
            n += it[0] > 0;
        }
        static const char* const lockText[] = { "no lock", "a key", "bound by magic", "locked" };
        snprintf(b, sizeof b, "Room %d/%d: chest %d, %s, %d item%s", s.zone, s.room, s.chest, lockText[s.lock & 3], n,
            n == 1 ? "" : "s");
        return b;
    } else if (s.kind == "door") {
        snprintf(b, sizeof b, "Room %d/%d: door %d leads into room %d/%d", s.zone, s.room, s.door, s.toZone, s.toRoom);
        return b;
    } else if (s.kind == "spawn-remove") {
        snprintf(b, sizeof b, "Room %d/%d: remove spawn %d (enemy or object)", s.zone, s.room, s.spawn);
        return b;
    } else if (s.kind == "spawn-copy") {
        snprintf(b, sizeof b, "Room %d/%d: copy spawn %d of room %d/%d to tile %d, %d", s.zone, s.room, s.spawn,
            s.fromZone, s.fromRoom, s.tileX, s.tileZ);
        return b;
    } else if (s.kind == "remove") {
        snprintf(b, sizeof b, "Room %d/%d: remove object %d%s", s.zone, s.room, s.object,
            s.collision == "clear" ? " and its floor and walls" : "");
    } else if (s.kind == "copy") {
        std::string list;
        for (size_t k = 0; k < s.objects.size(); ++k) {
            list += (k ? ", " : "") + std::to_string(s.objects[k]);
        }
        snprintf(b, sizeof b, "Room %d/%d: copy object%s %s of room %d/%d to %d, %d, %d", s.zone, s.room,
            s.objects.size() > 1 ? "s" : "", list.c_str(), s.fromZone, s.fromRoom, s.at[0], s.at[1], s.at[2]);
    } else {
        const char* name = strrchr(s.model.c_str(), '/');
        snprintf(b, sizeof b, "Room %d/%d: model %s at %d, %d, %d", s.zone, s.room, name ? name + 1 : s.model.c_str(),
            s.at[0], s.at[1], s.at[2]);
    }
    std::string out = b;
    if ((s.kind == "copy" || s.kind == "model") && s.collision != "surface") {
        out += s.collision == "solid" ? " (solid)" : " (no collision)";
    }
    return out;
}

// A model from outside the mod folder: a .glb is copied in, so the mod
// carries it; a .gltf (several files) is kept where it is.
std::string adopt_model(const std::string& path)
{
    if (path.size() < 4 || path.compare(path.size() - 4, 4, ".glb") != 0 || path.rfind(modDir + "/", 0) == 0) {
        return path;
    }
    const char* name = strrchr(path.c_str(), '/');
    std::string rel = std::string("models/") + (name ? name + 1 : path.c_str());
    FILE* in = fopen(path.c_str(), "rb");
    if (in == nullptr || !make_dirs(modDir + "/models")) {
        if (in != nullptr) {
            fclose(in);
        }
        return path;
    }
    FILE* out = fopen((modDir + "/" + rel).c_str(), "wb");
    char buf[65536];
    size_t n;
    while (out != nullptr && (n = fread(buf, 1, sizeof buf, in)) > 0) {
        fwrite(buf, 1, n, out);
    }
    fclose(in);
    if (out == nullptr) {
        return path;
    }
    fclose(out);
    return rel;
}

void status_line(const PcEditorHost& host)
{
    std::string built = modDir + "/game";
    bool playing = host.mod_dir != nullptr && built == host.mod_dir;
    int st = jobState;
    const char* text;
    ImVec4 colour(0.6f, 0.62f, 0.66f, 1);
    if (st == 1) {
        text = "Building...";
    } else if (st == 3) {
        text = "The build failed: see Build messages in the Room builder.";
        colour = ImVec4(0.95f, 0.45f, 0.4f, 1);
    } else if (dirty) {
        text = "Changes not saved yet.";
        colour = ImVec4(0.95f, 0.75f, 0.35f, 1);
    } else if (st == 2) {
        text = playing ? "Built. Restart to see the newest build." : "Built. Press Play to try it.";
        colour = ImVec4(0.45f, 0.8f, 0.5f, 1);
    } else if (playing) {
        text = "The game runs with this mod.";
        colour = ImVec4(0.45f, 0.8f, 0.5f, 1);
    } else {
        text = steps.empty() ? "No changes yet." : "Saved, not built yet.";
    }
    ImGui::TextColored(colour, "%s", text);
}

// QA: VS_EDITOR_BUILDER_TEST="dir:PATH;remove:N;collision:MODE;copy:Z/R:LIST;model:PATH;spawnremove:N;
//     wait:N;tab:NAME;scriptset:S:AT:KEY:VALUE;scripttext:S:I:TEXT;scriptadd:S:AT:COMMAND;scriptremove:S:AT;scriptmessage:S:AT:TEXT;scriptnew;triggerremove:I;triggeradd:JSON;triggerform:KIND:X:Z:FLAG:OP (S: number or entry; Scripts window open);chestequip:I:SLOT:Z/R:CHEST:FROMSLOT|:empty;paint:MODE:SX:SZ[:Y[:SIZE]];chest:I:LOCK:ID:COUNT;clear:N;picktest;spotpixel:SX:SY;spawncopy:N;spawnfrom:Z/R:N;click:X:Y;scriptselect:S:AT;door:I:Z/R;turn:DEG;place:X:Y:Z;music:N;build;apply;play"
// runs those buttons once in the first room, in order (build waits for the
// build to end before the next token).
void test_steps(const PcEditorHost& host, long zone, long room, const int at[3])
{
    static const char* env = SDL_getenv("VS_EDITOR_BUILDER_TEST");
    static std::vector<std::string> tokens;
    static bool parsed;
    if (env == nullptr || zone <= 0) {
        return;
    }
    if (!parsed) {
        std::string t;
        for (const char* p = env;; ++p) {
            if (*p == ';' || *p == '\0') {
                if (!t.empty()) {
                    tokens.push_back(t);
                }
                t.clear();
                if (*p == '\0') {
                    break;
                }
            } else {
                t += *p;
            }
        }
        parsed = true;
    }
    if (tokens.empty() || jobState == 1) {
        return;
    }
    std::string t = tokens.front();
    tokens.erase(tokens.begin());
    if (t.rfind("wait:", 0) == 0) { // wait:N frames
        int n = atoi(t.c_str() + 5);
        if (n > 1) {
            tokens.insert(tokens.begin(), "wait:" + std::to_string(n - 1));
        }
        return;
    }
    Step s;
    s.zone = (int)zone;
    s.room = (int)room;
    memcpy(s.at, spotOn ? spot : at, sizeof s.at);
    if (t.rfind("dir:", 0) == 0) {
        open_folder(t.substr(4));
    } else if (t.rfind("remove:", 0) == 0) {
        s.kind = "remove";
        s.object = atoi(t.c_str() + 7);
        add_step(s);
    } else if (t.rfind("copy:", 0) == 0 && sscanf(t.c_str() + 5, "%d/%d", &s.fromZone, &s.fromRoom) == 2) {
        s.kind = "copy";
        s.objects = parse_list(strchr(t.c_str() + 5, ':') ? strchr(t.c_str() + 5, ':') + 1 : "");
        add_step(s);
    } else if (t.rfind("model:", 0) == 0) {
        s.kind = "model";
        s.model = adopt_model(t.substr(6));
        add_step(s);
    } else if (t.rfind("spawnremove:", 0) == 0) {
        s.kind = "spawn-remove";
        s.spawn = atoi(t.c_str() + 12);
        add_step(s);
    } else if (t.rfind("spawncopy:", 0) == 0) {
        s.kind = "spawn-copy";
        s.fromZone = (int)zone;
        s.fromRoom = (int)room;
        s.spawn = atoi(t.c_str() + 10);
        s.tileX = at[0] / 128;
        s.tileZ = at[2] / 128;
        add_step(s);
    } else if (sscanf(t.c_str(), "spawnfrom:%d/%d:%d", &s.fromZone, &s.fromRoom, &s.spawn) == 3) {
        s.kind = "spawn-copy";
        s.tileX = at[0] / 128;
        s.tileZ = at[2] / 128;
        add_step(s);
    } else if (t == "picktest") { // Ashley's feet -> picture -> floor: should come back
        float sx, sy;
        int p[3] = { 0, 0, 0 };
        bool ok = scene_project(host, at[0], at[1], at[2], &sx, &sy) && scene_floor_at(host, sx, sy, at[1], p);
        SDL_Log("builder test: picktest feet %d,%d,%d -> pixel %.1f,%.1f -> floor %d,%d,%d (%s)", at[0], at[1], at[2], sx,
            sy, p[0], p[1], p[2], ok ? "ok" : "missed");
        // and a point two tiles further along +x, through its pixel
        int q[3] = { at[0] + 256, at[1], at[2] };
        if (scene_project(host, q[0], q[1], q[2], &sx, &sy) && scene_floor_at(host, sx, sy, at[1], p)) {
            SDL_Log("builder test: picktest +2 tiles %d,%d,%d -> floor %d,%d,%d", q[0], q[1], q[2], p[0], p[1], p[2]);
        }
    } else if (t.rfind("spotpixel:", 0) == 0) { // spotpixel:SX:SY (game-picture pixels)
        float sx = 0, sy = 0;
        if (sscanf(t.c_str(), "spotpixel:%f:%f", &sx, &sy) == 2 && scene_floor_at(host, sx, sy, at[1], spot)) {
            spotOn = true;
        }
    } else if (t.rfind("clear:", 0) == 0) {
        s.kind = "remove";
        s.object = atoi(t.c_str() + 6);
        s.collision = "clear";
        steps.push_back(s);
        dirty = true;
    } else if (t.rfind("turn:", 0) == 0 || t.rfind("place:", 0) == 0) { // the last piece
        for (size_t i = steps.size(); i-- > 0;) {
            if (steps[i].kind == "copy" || steps[i].kind == "model") {
                if (t[0] == 't') {
                    steps[i].turn = atoi(t.c_str() + 5);
                } else {
                    sscanf(t.c_str(), "place:%d:%d:%d", &steps[i].at[0], &steps[i].at[1], &steps[i].at[2]);
                }
                dirty = true;
                break;
            }
        }
    } else if (t.rfind("paint:", 0) == 0) { // paint:wall|floor|erase:SX:SZ[:Y][:SIZE]
        char mode[8] = {};
        int sx = 0, sz = 0, y = 0, size = 1;
        int n = sscanf(t.c_str(), "paint:%7[a-z]:%d:%d:%d:%d", mode, &sx, &sz, &y, &size);
        if (n >= 3) {
            brushMode = mode[0] == 'w' ? 1 : mode[0] == 'e' ? 2 : 0;
            brushY = y;
            brushSize = n >= 5 ? size : 1;
            paint_at(zone, room, sx, sz);
        }
    } else if (t.rfind("chestequip:", 0) == 0) { // chestequip:I:SLOT:Z/R:CHEST:FROMSLOT or :empty
        int i = 0, fz = 0, fr = 0, fc = 0;
        char slot[16] = {}, from[16] = {};
        int n = sscanf(t.c_str(), "chestequip:%d:%15[a-z0-9]:%d/%d:%d:%15[a-z0-9]", &i, slot, &fz, &fr, &fc, from);
        for (Step& st : steps) {
            if (st.kind == "chest" && st.zone == zone && st.room == room && st.chest == i) {
                if (strstr(t.c_str(), ":empty") != nullptr) {
                    st.equip[slot] = { -1, 0, 0, 0 };
                } else if (n == 6) {
                    for (int k = 0; k < 8; ++k) {
                        if (strcmp(from, kEquipSlots[k].name) == 0) {
                            st.equip[slot] = { fz, fr, fc, k };
                        }
                    }
                }
                dirty = true;
            }
        }
    } else if (t.rfind("tab:", 0) == 0) {
        selectTab = t.substr(4);
    } else if (t.rfind("chest:", 0) == 0) { // chest:I:LOCK:ID:COUNT
        s.kind = "chest";
        if (sscanf(t.c_str(), "chest:%d:%d:%d:%d", &s.chest, &s.lock, &s.items[0][0], &s.items[0][1]) == 4) {
            add_step(s);
        }
    } else if (t.rfind("door:", 0) == 0) { // door:I:Z/R
        s.kind = "door";
        if (sscanf(t.c_str(), "door:%d:%d/%d", &s.door, &s.toZone, &s.toRoom) == 3) {
            add_step(s);
        }
    } else if (t.rfind("music:", 0) == 0) {
        s.kind = "music";
        s.music = atoi(t.c_str() + 6);
        add_step(s);
    } else if (float cx, cy; sscanf(t.c_str(), "click:%f:%f", &cx, &cy) == 2) { // window pixels
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(cx, cy);
        io.AddMouseButtonEvent(0, true); // ImGui spreads these over the next frames
        io.AddMouseButtonEvent(0, false);
    } else if (t.rfind("script", 0) == 0 || t.rfind("trigger", 0) == 0) {
        if (!scripts_test_edit(t.c_str())) { // the Scripts window still reads the room
            tokens.insert(tokens.begin(), t);
        }
    } else if (t.rfind("collision:", 0) == 0) {
        for (int k = 0; k < 3; ++k) {
            if (t.substr(10) == kCollisionModes[k]) {
                collisionChoice = k;
            }
        }
    } else if (t == "build") {
        start_build(host);
    } else if (t == "apply") {
        applyAfterBuild = true;
        start_build(host);
    } else if (t == "play" && jobState == 2) {
        restart_with_mod();
    }
    SDL_Log("builder test: %s (%s)", t.c_str(), message.c_str());
}

// The Floor tab: brush settings; the painting itself is done in builder_draw.
void floor_ui(long zone, long room, int ashleyY)
{
    if (floorZone != zone || floorRoom != room) {
        floorZone = zone;
        floorRoom = room;
        brushY = ashleyY;
    }
    if (!walk_map().ok) {
        empty_state("This room has no walk map.");
        return;
    }
    ImGui::Checkbox("Paint on the Game panel", &brushOn);
    tooltip("On: the walk map shows over the Game panel and clicks paint it (markers hide).\n"
            "Pause the game first (F2) so the camera stays still.");
    static const char* const modes[] = { "Floor", "Wall", "Erase" };
    for (int k = 0; k < 3; ++k) {
        if (k) {
            ImGui::SameLine();
        }
        ImGui::RadioButton(modes[k], &brushMode, k);
    }
    tooltip("Floor: Ashley can stand there, at the height below.\n"
            "Wall: he cannot go there.\n"
            "Erase: takes your paint away (back to the room's own map).");
    ImGui::BeginDisabled(brushMode != 0);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6);
    ImGui::DragInt("Height", &brushY, 4.0f, -2000, 2000);
    tooltip("World y of the floor you paint (more negative is higher; one step is 16,\n"
            "Ashley climbs about 64 without jumping). Alt+click a cell on the Game panel\n"
            "to take its height.");
    ImGui::SameLine();
    if (ImGui::SmallButton("Ashley's")) {
        brushY = ashleyY;
    }
    tooltip("The height Ashley stands at.");
    ImGui::EndDisabled();
    int size = brushSize == 4 ? 2 : brushSize == 2 ? 1 : 0;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9);
    static const char* const sizes[] = { "1 sub-cell (32)", "2 x 2 (64)", "4 x 4 (a tile)" };
    if (ImGui::Combo("Brush", &size, sizes, 3)) {
        brushSize = size == 2 ? 4 : size == 1 ? 2 : 1;
    }
    ImGui::TextDisabled("Colours: green = Ashley's height, blue lower, orange higher, red wall;\n"
                        "a white edge marks your paint. Apply now makes it real.");
    if (const Step* st = paint_step(zone, room, false)) {
        ImGui::Text("%d sub-cells painted in this room.", (int)st->cells.size());
    }
}

// A chest's equipment slots: keep, empty, or a copy of one found in a chest
// of the game (its stats come whole with it). c = the chest in memory.
void equipment_ui(const PcEditorHost& host, const unsigned char* c, Step& mine)
{
    load_equipment(host);
    if (!ImGui::TreeNodeEx("Weapons and armour", mine.equip.empty() ? 0 : ImGuiTreeNodeFlags_DefaultOpen)) {
        return;
    }
    if (equipState == 1) {
        ImGui::TextDisabled("Reading the chests of your disc...");
    } else if (equipState == 3) {
        ImGui::TextDisabled("The list of the game's equipment could not be read (modbuild.py).");
    }
    std::vector<EquipSource> list;
    {
        std::lock_guard<std::mutex> g(equipLock);
        list = equipCatalogue;
    }
    for (int k = 0; k < 8; ++k) {
        const EquipSlot& es = kEquipSlots[k];
        const unsigned char* slot = c + 20 + es.offset;
        int nowId = slot[0] == 0 ? 0 : es.idBytes == 1 ? slot[4] : (slot[4] | slot[5] << 8);
        std::string current = nowId ? item_label(host, nowId) : "empty";
        auto it = mine.equip.find(es.name);
        std::string preview = "Keep: " + current;
        if (it != mine.equip.end()) {
            const std::vector<int>& v = it->second;
            if (v[0] < 0) {
                preview = "Empty";
            } else {
                int id = 0;
                for (const EquipSource& e : list) {
                    if (e.zone == v[0] && e.room == v[1] && e.chest == v[2] && e.slot == v[3]) {
                        id = e.id;
                    }
                }
                char from[48];
                snprintf(from, sizeof from, " (chest of %d/%d)", v[0], v[1]);
                preview = (id ? item_label(host, id) : std::string("?")) + from;
            }
        }
        ImGui::PushID(k);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16);
        if (ImGui::BeginCombo(es.label, preview.c_str(), ImGuiComboFlags_HeightLarge)) {
            if (ImGui::Selectable(("Keep: " + current).c_str(), it == mine.equip.end())) {
                mine.equip.erase(es.name);
                dirty = true;
            }
            if (ImGui::Selectable("Empty", it != mine.equip.end() && it->second[0] < 0)) {
                mine.equip[es.name] = { -1, 0, 0, 0 };
                dirty = true;
            }
            ImGui::Separator();
            for (const EquipSource& e : list) {
                if (!same_kind(kEquipSlots[e.slot].name, es.name)) {
                    continue;
                }
                char label[128];
                snprintf(label, sizeof label, "%s  (chest of %d/%d)##%d_%d_%d_%d", item_label(host, e.id).c_str(), e.zone,
                    e.room, e.zone, e.room, e.chest, e.slot);
                if (ImGui::Selectable(label)) {
                    mine.equip[es.name] = { e.zone, e.room, e.chest, e.slot };
                    dirty = true;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::PopID();
    }
    ImGui::TextDisabled("Each piece comes from a chest of the game with its stats, gems and name.");
    ImGui::TreePop();
}

// The room's chests (vs_battle_roomData.section13, 564 bytes each: lock
// +12, key +14, the loot's three misc slots at +20+532) and this mod's
// version of each, edited in place in the change list.
void chests_ui(const PcEditorHost& host, long zone, long room)
{
    Location list;
    long len = 0;
    int n = 0;
    if (read_num("vs_battle_roomData.header.section13Len", &len) && resolve_path("vs_battle_roomData.section13*", &list)
        && list.addr != 0 && len >= 564 && len < 564 * 32 && readable(list.addr, (size_t)len)) {
        n = (int)(len / 564);
    }
    if (n == 0) {
        empty_state("This room has no chest.");
        return;
    }
    static const char* const locks[] = { "No lock", "Key", "Bound by magic", "Locked" };
    for (int i = 0; i < n; ++i) {
        const unsigned char* c = (const unsigned char*)list.addr + i * 564;
        Step* mine = nullptr;
        for (Step& st : steps) {
            if (st.kind == "chest" && st.zone == zone && st.room == room && st.chest == i) {
                mine = &st;
            }
        }
        ImGui::PushID(i);
        int16_t tx, tz;
        memcpy(&tx, c, 2);
        memcpy(&tz, c + 2, 2);
        char title[96];
        snprintf(title, sizeof title, "Chest %d at tile %d, %d%s", i, tx, tz, mine ? "  (changed by this mod)" : "");
        ImGui::SeparatorText(title);
        if (mine == nullptr) {
            int16_t lock, key;
            memcpy(&lock, c + 12, 2);
            memcpy(&key, c + 14, 2);
            ImGui::TextDisabled("%s%s", lock >= 0 && lock < 4 ? locks[lock] : "?",
                lock == 1 ? (", key: " + item_label(host, key)).c_str() : "");
            for (int k = 0; k < 3; ++k) {
                uint16_t id;
                memcpy(&id, c + 20 + 532 + 4 * k, 2);
                if (id != 0) {
                    ImGui::TextDisabled("  %s x%d", item_label(host, id).c_str(), c[20 + 532 + 4 * k + 3]);
                }
            }
            if (ImGui::Button("Change in this mod")) {
                Step s;
                s.zone = (int)zone;
                s.room = (int)room;
                s.kind = "chest";
                s.chest = i;
                s.lock = lock >= 0 && lock < 4 ? lock : 0;
                s.key = key;
                for (int k = 0; k < 3; ++k) {
                    uint16_t id;
                    memcpy(&id, c + 20 + 532 + 4 * k, 2);
                    s.items[k][0] = id;
                    s.items[k][1] = id ? c[20 + 532 + 4 * k + 3] : 1;
                }
                add_step(s);
            }
            tooltip("Adds this chest to the mod: then set its lock and items here.\n"
                    "Its weapons and armour stay as they are.");
        } else {
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9);
            if (ImGui::Combo("Lock", &mine->lock, locks, 4)) {
                dirty = true;
            }
            tooltip("Bound by magic needs the Unlock spell; Locked cannot be opened.");
            if (mine->lock == 1) {
                ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5);
                if (ImGui::InputInt("Key item", &mine->key, 0)) {
                    dirty = true;
                }
                ImGui::SameLine();
                ImGui::TextDisabled("%s", item_label(host, mine->key).c_str());
            }
            for (int k = 0; k < 3; ++k) {
                ImGui::PushID(k);
                ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5);
                if (ImGui::InputInt("##id", &mine->items[k][0], 0)) {
                    mine->items[k][0] = mine->items[k][0] < 0 ? 0 : mine->items[k][0] > 65535 ? 65535 : mine->items[k][0];
                    dirty = true;
                }
                tooltip("Item number (0: empty slot). The name shows on the right.");
                ImGui::SameLine();
                ImGui::SetNextItemWidth(ImGui::GetFontSize() * 4);
                if (ImGui::InputInt("##count", &mine->items[k][1], 0)) {
                    mine->items[k][1] = mine->items[k][1] < 1 ? 1 : mine->items[k][1] > 99 ? 99 : mine->items[k][1];
                    dirty = true;
                }
                tooltip("How many.");
                ImGui::SameLine();
                ImGui::TextDisabled("%s", item_label(host, mine->items[k][0]).c_str());
                ImGui::PopID();
            }
            equipment_ui(host, c, *mine);
        }
        ImGui::PopID();
    }
}

// The mod's changes, in all rooms: each can be taken out; added pieces
// open to be moved, turned or given another collision.
void changes_ui(bool haveAshley, const int at[3])
{
    if (steps.empty()) {
        empty_state("None yet. Use the room's tabs below: pieces, enemies, doors, music.");
    }
    int drop = -1;
    for (size_t i = 0; i < steps.size(); ++i) {
        ImGui::PushID((int)i);
        if (ImGui::SmallButton("x")) {
            drop = (int)i;
        }
        tooltip("Takes this change out of the mod.");
        ImGui::SameLine();
        Step& st = steps[i];
        if (st.kind == "copy" || st.kind == "model") {
            bool open = ImGui::TreeNodeEx("##piece", ImGuiTreeNodeFlags_SpanAvailWidth, "%s", step_text(st).c_str());
            tooltip("Open to move or turn this piece. Then Apply now shows it in the room.");
            if (open) {
                ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
                if (ImGui::DragInt3("Place", st.at, 2.0f, -32000, 32000)) {
                    dirty = true;
                }
                tooltip("x, y, z of the piece's bottom centre (a tile is 128; y goes up as it gets\n"
                        "more negative). Drag a field, or double-click it to type.\n"
                        "Ctrl+click a field to type a value too.");
                ImGui::SameLine();
                ImGui::BeginDisabled(!haveAshley);
                if (ImGui::SmallButton("To Ashley")) {
                    for (int k = 0; k < 3; ++k) {
                        st.at[k] = at[k];
                    }
                    dirty = true;
                }
                ImGui::EndDisabled();
                tooltip("Puts the piece's bottom centre at Ashley's feet.");
                ImGui::SameLine();
                if (ImGui::SmallButton(pickTarget == (int)i ? "Click the Game panel..." : "Pick")) {
                    pickTarget = pickTarget == (int)i ? -2 : (int)i;
                }
                tooltip("Click a floor point on the Game panel to put the piece there\n"
                        "(Esc or right click cancels). Apply now shows it.");
                static const char* const turns[] = { "0", "90", "180", "270" };
                int t = st.turn / 90;
                ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5);
                if (ImGui::Combo("Turn (degrees)", &t, turns, 4)) {
                    st.turn = t * 90;
                    dirty = true;
                }
                int c = st.collision == "solid" ? 1 : st.collision == "none" ? 2 : 0;
                ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
                if (ImGui::Combo("Collision##piece", &c, kCollisionLabels, 3)) {
                    st.collision = kCollisionModes[c];
                    dirty = true;
                }
                ImGui::TreePop();
            }
        } else {
            ImGui::TextUnformatted(step_text(st).c_str());
        }
        ImGui::PopID();
    }
    if (drop >= 0 && steps[drop].kind == "script-new") { // with what was added to it
        script_new(steps[drop].zone, steps[drop].room, steps[drop].script, false);
    } else if (drop >= 0) {
        steps.erase(steps.begin() + drop);
        dirty = true;
    }
}

} // namespace

std::string shell_quoted(const std::string& s) { return quoted(s); }
std::string port_tool(const char* name)
{
    std::string t = tool_path();
    size_t slash = t.rfind('/');
    return t.empty() ? t : t.substr(0, slash + 1) + name;
}
// The spawn point reads 0/0 until a room loads; no room is in zone 0.
bool room_now(long* zone, long* room) { return current_room(zone, room) && *zone != 0; }

namespace {

Step* script_step(const ScriptPlace& p, const char* kind)
{
    for (Step& s : steps) {
        if (s.kind == kind && s.zone == p.zone && s.room == p.room && s.script == p.script && s.scriptAt == p.at) {
            return &s;
        }
    }
    return nullptr;
}

Step& new_script_step(const ScriptPlace& p, const char* kind)
{
    Step s;
    s.kind = kind;
    s.zone = (int)p.zone;
    s.room = (int)p.room;
    s.script = p.script;
    s.scriptAt = p.at;
    steps.push_back(s);
    return steps.back();
}

void drop_step(Step* s)
{
    if (s != nullptr) {
        steps.erase(steps.begin() + (s - steps.data()));
        dirty = true;
    }
}

} // namespace

const int* script_setting(const ScriptPlace& p, const std::string& key)
{
    Step* s = script_step(p, "script-set");
    auto it = s != nullptr ? s->settings.find(key) : std::map<std::string, int>::iterator();
    return s != nullptr && it != s->settings.end() ? &it->second : nullptr;
}

void script_setting_change(const ScriptPlace& p, const std::string& command, const std::string& key, int v, int own)
{
    Step* s = script_step(p, "script-set");
    if (v == own) { // back to the game's value: no change
        if (s != nullptr && s->settings.erase(key) != 0) {
            dirty = true;
            if (s->settings.empty()) {
                drop_step(s);
            }
        }
        return;
    }
    if (s == nullptr) {
        s = &new_script_step(p, "script-set");
        s->command = command;
    }
    s->settings[key] = v;
    dirty = true;
}

const std::string* script_text(const ScriptPlace& p)
{
    Step* s = script_step(p, "script-text");
    return s != nullptr ? &s->text : nullptr;
}

void script_text_change(const ScriptPlace& p, const std::string& text, const std::string& own)
{
    Step* s = script_step(p, "script-text");
    if (text == own) {
        drop_step(s);
        return;
    }
    if (s == nullptr) {
        s = &new_script_step(p, "script-text");
    }
    s->text = text;
    dirty = true;
}

bool script_removed(const ScriptPlace& p) { return script_step(p, "script-remove") != nullptr; }

void script_remove(const ScriptPlace& p, const std::string& command, bool on)
{
    if (!on) {
        drop_step(script_step(p, "script-remove"));
    } else if (!script_removed(p)) {
        drop_step(script_step(p, "script-set"));
        new_script_step(p, "script-remove").command = command;
        dirty = true;
    }
}

std::vector<ScriptAdded> script_added(const ScriptPlace& p)
{
    std::vector<ScriptAdded> out;
    for (size_t i = 0; i < steps.size(); ++i) {
        const Step& s = steps[i];
        if (s.kind == "script-add" && s.zone == p.zone && s.room == p.room && s.script == p.script && s.scriptAt == p.at) {
            out.push_back({ (int)i, s.command, s.settings });
        }
    }
    return out;
}

void script_add(const ScriptPlace& p, const std::string& command, const std::map<std::string, int>& settings)
{
    Step& s = new_script_step(p, "script-add");
    s.command = command;
    s.settings = settings;
    dirty = true;
}

void script_added_set(int step, const std::string& key, int v)
{
    steps[step].settings[key] = v;
    dirty = true;
}

int script_added_move(int step, int by)
{
    const Step a = steps[step];
    for (int i = step + by; i >= 0 && i < (int)steps.size(); i += by) {
        const Step& s = steps[i];
        if (s.kind == a.kind && s.zone == a.zone && s.room == a.room && s.script == a.script && s.scriptAt == a.scriptAt) {
            std::swap(steps[step], steps[i]);
            dirty = true;
            return i;
        }
    }
    return step;
}

std::vector<ScriptPlace> scripts_changed()
{
    std::vector<ScriptPlace> out;
    for (const Step& s : steps) {
        if (s.kind.rfind("script-", 0) == 0) {
            out.push_back({ s.zone, s.room, s.script, s.scriptAt });
        }
    }
    return out;
}

std::vector<int> scripts_new(long zone, long room)
{
    std::vector<int> out;
    for (const Step& s : steps) {
        if (s.kind == "script-new" && s.zone == zone && s.room == room) {
            out.push_back(s.script);
        }
    }
    return out;
}

void script_new(long zone, long room, int script, bool on)
{
    for (size_t i = steps.size(); !on && i-- > 0;) {
        const Step& s = steps[i];
        if (s.zone == zone && s.room == room && s.script == script
            && (s.kind.rfind("script-", 0) == 0 || s.kind == "trigger-add")) {
            steps.erase(steps.begin() + i);
        }
    }
    if (on) {
        new_script_step({ zone, room, script, 0 }, "script-new");
    }
    dirty = true;
}

bool trigger_removed(long zone, long room, int i)
{
    return script_step({ zone, room, 0, i }, "trigger-remove") != nullptr;
}

void trigger_remove(long zone, long room, int i, bool on)
{
    if (!on) {
        drop_step(script_step({ zone, room, 0, i }, "trigger-remove"));
    } else if (!trigger_removed(zone, room, i)) {
        new_script_step({ zone, room, 0, i }, "trigger-remove");
        dirty = true;
    }
}

std::vector<TriggerAdded> triggers_added(long zone, long room)
{
    std::vector<TriggerAdded> out;
    for (size_t i = 0; i < steps.size(); ++i) {
        const Step& s = steps[i];
        if (s.kind == "trigger-add" && s.zone == zone && s.room == room) {
            TriggerAdded t { (int)i, s.script, "", {} };
            t.text = trigger_words(s.text, t.area);
            out.push_back(t);
        }
    }
    return out;
}

void trigger_add(long zone, long room, const std::string& json)
{
    Json v;
    const char* p = json.c_str();
    const Json* run = parse(p, v) ? v.get("run") : nullptr;
    if (run == nullptr) {
        return;
    }
    new_script_step({ zone, room, (int)run->num, 0 }, "trigger-add").text = json;
    dirty = true;
}

void change_drop(int step) { drop_step(&steps[step]); }

bool ashley_at(int at[3])
{
    std::vector<SceneObject> s;
    scene_collect(s);
    for (const SceneObject& o : s) {
        if (o.kind == SK_ACTOR && o.label == "Ashley") {
            at[0] = o.x;
            at[1] = o.y;
            at[2] = o.z;
            return true;
        }
    }
    return false;
}

bool ashley_tile(int* x, int* z)
{
    int at[3];
    if (!ashley_at(at)) {
        return false;
    }
    *x = at[0] / 128;
    *z = at[2] / 128;
    return true;
}

void builder_apply_ui(const PcEditorHost& host)
{
    ImGui::BeginDisabled(jobState == 1 || steps.empty() || host.reload_room == nullptr);
    if (ImGui::Button("Apply now")) {
        applyAfterBuild = true;
        start_build(host);
    }
    ImGui::EndDisabled();
    tooltip("Saves, builds, and reloads the room Ashley is in with the mod: no restart.\n"
            "Ashley stays where he is. Enemies of the room come back as on any room entry.");
}

void builder_status(const PcEditorHost& host) { status_line(host); }

// Each frame, window shown or not: the recipe opened, and a finished
// "Apply now" build put in the game.
void builder_tick(const PcEditorHost& host)
{
    if (!loaded) {
        std::string d = default_mod_dir();
        if (host.mod_dir != nullptr) { // playing a built mod: open its recipe
            std::string m = host.mod_dir;
            if (m.size() > 5 && m.compare(m.size() - 5, 5, "/game") == 0) {
                d = m.substr(0, m.size() - 5);
            }
        }
        open_folder(d);
    }
    if (applyAfterBuild && jobState != 1) {
        applyAfterBuild = false;
        if (jobState == 2 && host.reload_room != nullptr) {
            static std::string gameDir;
            gameDir = modDir + "/game";
            host.reload_room(gameDir.c_str());
            say("Built. The room reloads as soon as Ashley is free to move (unpause the game if needed).");
        }
    }
}

void builder_window(bool* show, const PcEditorHost& host)
{
    if (!*show) {
        return;
    }
    if (!ImGui::Begin(kBuilder, show)) {
        ImGui::End();
        return;
    }
    long zone = -1, room = -1;
    bool inRoom = current_room(&zone, &room);
    int count = 0;
    uintptr_t base = inRoom ? geometry(&count) : 0;
    static bool testSelect = SDL_getenv("VS_EDITOR_BUILDER_SELECT") != nullptr;
    if (selZone != zone || selRoom != room) {
        selected = -1;
        selZone = zone;
        selRoom = room;
    }
    if (testSelect && base != 0 && zone > 0) { // QA: in the first real room
        selected = atoi(SDL_getenv("VS_EDITOR_BUILDER_SELECT"));
        testSelect = false;
    }
    hovered = -1;

    // --- the mod ---
    ImGui::SeparatorText("Mod");
    ImGui::SetNextItemWidth(-90);
    if (ImGui::InputText("##folder", modDirEdit, sizeof modDirEdit, ImGuiInputTextFlags_EnterReturnsTrue)) {
        open_folder(modDirEdit);
    }
    tooltip("The mod's folder: its recipe (mod.json) and your models.\n"
            "Share the folder without its \"game\" subfolder: whoever plays it builds it from their own disc.\n"
            "Type another folder and press Enter to open it.");
    ImGui::SameLine();
    if (ImGui::Button("Open", ImVec2(-1, 0))) {
        open_folder(modDirEdit);
    }
    tooltip("Opens the folder typed on the left (a new folder starts an empty mod).");
    status_line(host);
    bool running = jobState == 1;
    builder_apply_ui(host);
    ImGui::SameLine();
    ImGui::BeginDisabled(!dirty);
    if (ImGui::Button("Save")) {
        if (save_recipe()) {
            say("Saved " + modDir + "/mod.json");
        }
    }
    ImGui::EndDisabled();
    tooltip("Writes the recipe (mod.json) into the mod folder.");
    ImGui::SameLine();
    ImGui::BeginDisabled(running || steps.empty());
    if (ImGui::Button("Build")) {
        start_build(host);
    }
    ImGui::EndDisabled();
    tooltip("Saves, then makes the game files from your disc into the folder's \"game\" subfolder.");
    ImGui::SameLine();
    ImGui::BeginDisabled(jobState != 2);
    if (ImGui::Button("Play with this mod")) {
        ImGui::OpenPopup("Restart with the mod?");
    }
    ImGui::EndDisabled();
    tooltip("Restarts the game with the built mod (the editor opens again).");
    if (ImGui::BeginPopupModal("Restart with the mod?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted("The game restarts at the title screen with this mod.\n"
                               "Progress since your last save is lost. Load your save to go back.");
        ImGui::Spacing();
        if (ImGui::Button("Restart now")) {
            restart_with_mod();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (!message.empty()) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(messageBad ? ImVec4(0.95f, 0.45f, 0.4f, 1) : ImVec4(0.6f, 0.62f, 0.66f, 1), "%s",
            message.c_str());
        ImGui::PopTextWrapPos();
    }
    {
        std::lock_guard<std::mutex> g(jobLock);
        if (!jobLog.empty() && ImGui::TreeNodeEx("Build messages", jobState == 3 ? ImGuiTreeNodeFlags_DefaultOpen : 0)) {
            if (ImFont* f = mono_font()) {
                ImGui::PushFont(f, 0);
            }
            ImGui::PushTextWrapPos(0);
            ImGui::TextUnformatted(jobLog.c_str());
            ImGui::PopTextWrapPos();
            if (mono_font()) {
                ImGui::PopFont();
            }
            ImGui::TreePop();
        }
    }

    // --- the recipe ---
    {
        int here[3];
        bool ashley = ashley_at(here);
        char changes[64];
        snprintf(changes, sizeof changes, "Changes in this mod (%d)###changes", (int)steps.size());
        if (ImGui::CollapsingHeader(changes, ImGuiTreeNodeFlags_DefaultOpen)) {
            changes_ui(ashley, here);
        }
        tooltip("Everything this mod changes, in all rooms. Open an added piece to move or turn it.");
    }

    // --- this room ---
    if (!inRoom || base == 0) {
        ImGui::SeparatorText("This room");
        empty_state("No room is loaded yet. Start or load a game: the room you are in shows here.");
        ImGui::End();
        return;
    }
    char title[64];
    snprintf(title, sizeof title, "Room %ld/%ld: %d objects", zone, room, count);
    ImGui::SeparatorText(title);
    int at[3];
    bool haveAshley = ashley_at(at);
    if (haveAshley) {
        lastAshleyY = at[1];
        test_steps(host, zone, room, at);
    }
    int place[3] = { at[0], at[1], at[2] }; // where new pieces go
    if (spotOn) {
        memcpy(place, spot, sizeof place);
    }
    bool havePlace = spotOn || haveAshley;
    // Six tabs in a narrow panel: a little less padding than elsewhere.
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(5, ImGui::GetStyle().FramePadding.y));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing, ImVec2(2, ImGui::GetStyle().ItemInnerSpacing.y));
    // Scroll rather than squeeze, with a list button: labels stay whole.
    bool tabs = ImGui::BeginTabBar("##builderTabs",
        ImGuiTabBarFlags_FittingPolicyScroll | ImGuiTabBarFlags_TabListPopupButton);
    ImGui::PopStyleVar(2);
    if (!tabs) {
        ImGui::End();
        return;
    }
    bool piecesTab = ImGui::BeginTabItem("Pieces", nullptr, tab_flags("Pieces"));
    tooltip("The room's objects (walls, floors, props): remove, copy, add from other rooms or your own models.");
    if (piecesTab) {
        if (ImGui::BeginTable("##objects", 3,
                ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable,
                ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 8))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Object", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableSetupColumn("Polygons", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableSetupColumn("Size (tiles)");
            ImGui::TableHeadersRow();
            for (int i = 0; i < count; ++i) {
                GeoObject g = describe(base, i);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                char label[32];
                snprintf(label, sizeof label, "%d", i);
                bool removed = is_removed(zone, room, i);
                if (removed) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.55f, 0.55f, 0.58f, 1));
                }
                if (ImGui::Selectable(label, selected == i, ImGuiSelectableFlags_SpanAllColumns)) {
                    selected = selected == i ? -1 : i;
                }
                if (ImGui::IsItemHovered()) {
                    hovered = i;
                }
                ImGui::TableNextColumn();
                ImGui::Text("%d", g.polys);
                ImGui::TableNextColumn();
                if (g.polys == 0) {
                    ImGui::TextUnformatted("empty");
                } else {
                    ImGui::Text("%.1f x %.1f x %.1f%s", (g.hi[0] - g.lo[0]) / 128.0, (g.hi[1] - g.lo[1]) / 128.0,
                        (g.hi[2] - g.lo[2]) / 128.0, removed ? "  (removed by the mod)" : "");
                }
                if (removed) {
                    ImGui::PopStyleColor();
                }
            }
            ImGui::EndTable();
        }
        if (selected >= count) {
            selected = -1;
        }
        if (selected < 0) {
            ImGui::TextDisabled("Select an object: it is outlined on the Game panel.");
        } else {
            ImGui::BeginDisabled(is_removed(zone, room, selected));
            if (ImGui::Button("Remove from room")) {
                Step s;
                s.zone = (int)zone;
                s.room = (int)room;
                s.kind = "remove";
                s.object = selected;
                s.collision = clearOnRemove ? "clear" : "keep";
                add_step(s);
                say("Object " + std::to_string(selected) + " will be removed (Apply now shows it).");
            }
            ImGui::EndDisabled();
            tooltip("The object is no longer drawn.");
            ImGui::SameLine();
            ImGui::Checkbox("Clear its floor and walls", &clearOnRemove);
            tooltip("Off: Ashley still bumps into it or stands on it where it was.\n"
                    "On: the heights it most likely made (equal to its top) take the height of the\n"
                    "floor around it. Walls of other pieces or of the room stay.");
            ImGui::SameLine();
            ImGui::BeginDisabled(!havePlace);
            if (ImGui::Button("Copy here")) {
                Step s;
                s.zone = (int)zone;
                s.room = (int)room;
                s.kind = "copy";
                s.fromZone = (int)zone;
                s.fromRoom = (int)room;
                s.objects = { selected };
                memcpy(s.at, place, sizeof s.at);
                add_step(s);
                say("A copy of object " + std::to_string(selected) + " will stand at the place for new pieces.");
            }
            ImGui::EndDisabled();
            tooltip("Adds a copy of this object with its bottom centre at the place for new pieces\n"
                    "(Ashley's feet, or the spot you picked), with the collision chosen below.");
        }

        // --- add pieces ---
        ImGui::SeparatorText("Add to this room");
        {
            int where = spotOn ? 1 : 0;
            ImGui::TextUnformatted("New pieces go");
            ImGui::SameLine();
            ImGui::RadioButton("at Ashley's feet", &where, 0);
            ImGui::SameLine();
            ImGui::RadioButton("on a spot", &where, 1);
            if (where == 1 && !spotOn) {
                if (haveAshley) {
                    memcpy(spot, at, sizeof spot);
                }
                pickTarget = -1;
            }
            spotOn = where == 1;
            if (spotOn) {
                ImGui::SameLine();
                if (ImGui::SmallButton(pickTarget == -1 ? "Click the Game panel..." : "Pick")) {
                    pickTarget = pickTarget == -1 ? -2 : -1;
                }
                tooltip("Click a floor point on the Game panel (Esc or right click cancels).\n"
                        "Pause the game first (F2) if Ashley keeps moving the camera.");
                ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
                ImGui::DragInt3("Spot", spot, 2.0f, -32000, 32000);
                tooltip("x, y, z of the spot (a tile is 128; y goes up as it gets more negative).");
            } else if (!haveAshley) {
                ImGui::TextDisabled("Walk into the room first.");
            } else {
                ImGui::TextDisabled("(%d, %d, %d)", at[0], at[1], at[2]);
            }
        }
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
        ImGui::Combo("Collision", &collisionChoice, kCollisionLabels, 3);
        tooltip("How new pieces stop Ashley (sub-tiles of 32 units):\n"
                "- Walk on its top: he stands on its surfaces and climbs low ones; tall parts block him.\n"
                "  Its floor over a blocked tile makes that tile walkable (inside the room's map).\n"
                "- Solid: everything under it is wall.\n"
                "- None: he walks through it.\n"
                "Removed objects keep their collision.");
        ImGui::TextUnformatted("From another room");
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5);
        ImGui::InputInt("Zone", &fromZone);
        tooltip("The zone of the room to copy from (the status bar shows the current one).");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5);
        ImGui::InputInt("Room", &fromRoom);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6);
        ImGui::InputTextWithHint("Objects", "3, 4-6", fromObjects, sizeof fromObjects);
        tooltip("Object numbers of that room, as this list shows them when you are there.\n"
                "Pieces from another zone bring their textures along.");
        ImGui::SameLine();
        std::vector<int> list = parse_list(fromObjects);
        ImGui::BeginDisabled(!havePlace || list.empty() || fromZone < 0 || fromRoom < 0);
        if (ImGui::Button("Add##copy")) {
            Step s;
            s.zone = (int)zone;
            s.room = (int)room;
            s.kind = "copy";
            s.fromZone = fromZone;
            s.fromRoom = fromRoom;
            s.objects = list;
            memcpy(s.at, place, sizeof s.at);
            add_step(s);
            say("Added: " + step_text(s));
        }
        ImGui::EndDisabled();
        ImGui::TextUnformatted("Your own model");
        ImGui::SetNextItemWidth(-ImGui::GetFontSize() * 4);
        ImGui::InputTextWithHint("##model", "/path/to/model.glb", modelPath, sizeof modelPath);
        tooltip("A glTF model (.glb, or .gltf with its files). 1.0 = one floor tile, y up.\n"
                "Its base colour texture (PNG) is reduced to 15 colours.\n"
                "A .glb is copied into the mod folder so the mod carries it.");
        ImGui::SameLine();
        ImGui::BeginDisabled(!havePlace || modelPath[0] == '\0');
        if (ImGui::Button("Add##model")) {
            if (access(modelPath, R_OK) != 0) {
                say(std::string("Cannot read ") + modelPath, true);
            } else {
                Step s;
                s.zone = (int)zone;
                s.room = (int)room;
                s.kind = "model";
                s.model = adopt_model(modelPath);
                memcpy(s.at, place, sizeof s.at);
                add_step(s);
                say("Added: " + step_text(s));
            }
        }
        ImGui::EndDisabled();

        ImGui::EndTabItem();
    }

    // --- enemies and objects ---
    bool enemiesTab = ImGui::BeginTabItem("Enemies", nullptr, tab_flags("Enemies"));
    tooltip("What the room creates when it loads: enemies, and objects such as crates.");
    if (enemiesTab) {
        {
            Location list;
            long n = 0;
            static int spawnSel = -1;
            static long spawnZone = -1, spawnRoom = -1;
            if (spawnZone != zone || spawnRoom != room) {
                spawnSel = -1;
                spawnZone = zone;
                spawnRoom = room;
            }
            if (!read_num("zoneContext.mpdEnemyCount", &n) || !resolve_path("zoneContext.mpdEnemies*", &list)
                || list.addr == 0 || n <= 0 || n > 64 || !readable(list.addr, (size_t)n * 40)) {
                empty_state("This room creates no enemies or objects.");
            } else {
                const unsigned char* e = (const unsigned char*)list.addr;
                for (int i = 0; i < n; ++i, e += 40) {
                    char label[96];
                    bool enemy = e[0] == 0;
                    if (enemy) {
                        snprintf(label, sizeof label, "%d  Enemy (kind %d) at tile %d, %d%s%s", i, e[4], e[12], e[14],
                            e[5] ? "  scene actor" : "", e[2] ? "  hidden" : "");
                    } else {
                        snprintf(label, sizeof label, "%d  Object (model %04X) at tile %d, %d", i, e[14] | e[15] << 8,
                            e[10], e[11]);
                    }
                    if (ImGui::Selectable(label, spawnSel == i)) {
                        spawnSel = spawnSel == i ? -1 : i;
                    }
                }
                if (spawnSel >= n) {
                    spawnSel = -1;
                }
                const unsigned char* sel = spawnSel >= 0 ? (const unsigned char*)list.addr + spawnSel * 40 : nullptr;
                bool sceneActor = sel != nullptr && sel[0] == 0 && sel[5] != 0;
                ImGui::BeginDisabled(sel == nullptr || sceneActor);
                if (ImGui::Button("Remove##spawn")) {
                    Step s;
                    s.zone = (int)zone;
                    s.room = (int)room;
                    s.kind = "spawn-remove";
                    s.spawn = spawnSel;
                    add_step(s);
                    say("Spawn " + std::to_string(spawnSel) + " will be removed.");
                }
                ImGui::SameLine();
                ImGui::BeginDisabled(!haveAshley);
                if (ImGui::Button("Copy to Ashley##spawn")) {
                    Step s;
                    s.zone = (int)zone;
                    s.room = (int)room;
                    s.kind = "spawn-copy";
                    s.fromZone = (int)zone;
                    s.fromRoom = (int)room;
                    s.spawn = spawnSel;
                    s.tileX = at[0] / 128;
                    s.tileZ = at[2] / 128;
                    add_step(s);
                    say("A copy of spawn " + std::to_string(spawnSel) + " will appear on Ashley's tile.");
                }
                ImGui::EndDisabled();
                ImGui::EndDisabled();
                if (sceneActor) {
                    ImGui::TextDisabled("A scene actor: the room's scenes use it, so it cannot be changed.");
                } else {
                    tooltip("Copies are made by the game itself, so they behave as the original\n"
                            "(a crate sets its floor heights).");
                }
            }
        }
        add_enemy_ui(host, zone, room, haveAshley, at);

        ImGui::EndTabItem();
    }

    // --- doors ---
    bool doorsTab = ImGui::BeginTabItem("Doors", nullptr, tab_flags("Doors"));
    tooltip("Where the room's doors lead.");
    if (doorsTab) {
        {
            Location list;
            long len = 0;
            static int doorSel = -1, toZone = 0, toRoom = 0;
            static long doorZone = -1, doorRoom = -1;
            if (doorZone != zone || doorRoom != room) {
                doorSel = -1;
                doorZone = zone;
                doorRoom = room;
            }
            int n = 0;
            if (read_num("vs_battle_roomData.header.doorSectionLen", &len) && resolve_path("vs_battle_roomData.doorSection*", &list)
                && list.addr != 0 && len > 0 && len < 12 * 64 && readable(list.addr, (size_t)len)) {
                n = (int)(len / 12);
            }
            if (n == 0) {
                empty_state("This room has no doors.");
            } else {
                const unsigned char* d = (const unsigned char*)list.addr;
                for (int i = 0; i < n; ++i, d += 12) {
                    int tile = d[2] | d[3] << 8;
                    char label[96];
                    snprintf(label, sizeof label, "%d  To room %d/%d, at tile %d, %d", i, d[0], d[1], tile & 31,
                        (tile >> 5) & 31);
                    for (const Step& st : steps) {
                        if (st.kind == "door" && st.zone == zone && st.room == room && st.door == i) {
                            snprintf(label, sizeof label, "%d  To room %d/%d (mod: %d/%d), at tile %d, %d", i, d[0], d[1],
                                st.toZone, st.toRoom, tile & 31, (tile >> 5) & 31);
                        }
                    }
                    if (ImGui::Selectable(label, doorSel == i)) {
                        doorSel = doorSel == i ? -1 : i;
                        if (doorSel >= 0) {
                            toZone = d[0];
                            toRoom = d[1];
                        }
                    }
                }
                if (doorSel >= n) {
                    doorSel = -1;
                }
                ImGui::BeginDisabled(doorSel < 0);
                ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5);
                ImGui::InputInt("##tozone", &toZone, 0);
                ImGui::SameLine();
                ImGui::TextUnformatted("/");
                ImGui::SameLine();
                ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5);
                ImGui::InputInt("##toroom", &toRoom, 0);
                toZone = toZone < 0 ? 0 : toZone > 255 ? 255 : toZone;
                toRoom = toRoom < 0 ? 0 : toRoom > 255 ? 255 : toRoom;
                ImGui::SameLine();
                if (ImGui::Button("Lead there")) {
                    for (size_t i = 0; i < steps.size(); ++i) {
                        if (steps[i].kind == "door" && steps[i].zone == zone && steps[i].room == room
                            && steps[i].door == doorSel) {
                            steps.erase(steps.begin() + i);
                            break;
                        }
                    }
                    Step s;
                    s.zone = (int)zone;
                    s.room = (int)room;
                    s.kind = "door";
                    s.door = doorSel;
                    s.toZone = toZone;
                    s.toRoom = toRoom;
                    add_step(s);
                    say("Door " + std::to_string(doorSel) + " will lead into room " + std::to_string(toZone) + "/"
                        + std::to_string(toRoom) + ".");
                }
                ImGui::EndDisabled();
                tooltip("Select a door, type a room (zone / room) and press Lead there.\n"
                        "Ashley arrives where one of the game's own doors into that room puts him,\n"
                        "so the room must have an entrance somewhere in the game. The door keeps its\n"
                        "place, its lock and its look. Room numbers: the status bar shows the current one.");
            }
        }

        ImGui::EndTabItem();
    }

    // --- music ---
    bool chestsTab = ImGui::BeginTabItem("Chests", nullptr, tab_flags("Chests"));
    tooltip("The room's chests: lock, key and up to three items.");
    if (chestsTab) {
        chests_ui(host, zone, room);
        ImGui::EndTabItem();
    }

    bool floorTab = ImGui::BeginTabItem("Floor", nullptr, tab_flags("Floor"));
    tooltip("The walk map: where Ashley can walk and how high. Paint it on the Game panel.");
    floorTabOpen = floorTab;
    if (floorTab) {
        floor_ui(zone, room, haveAshley ? at[1] : 0);
        ImGui::EndTabItem();
    }

    bool musicTab = ImGui::BeginTabItem("Music", nullptr, tab_flags("Music"));
    tooltip("The music of the zone this room belongs to.");
    if (musicTab) {
        ImGui::SeparatorText("Zone music");
        {
            long current = 0;
            read_num("zoneContext.musicId", &current);
            static int music = -1;
            static long musicZone = -1;
            if (musicZone != zone) {
                music = (int)current;
                musicZone = zone;
            }
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6);
            ImGui::InputInt("##music", &music);
            music = music < 0 ? 0 : music > 255 ? 255 : music;
            tooltip("The number of a music of the game (0: silence). The zone plays it in all its rooms.\n"
                    "Another zone's number borrows that zone's music.");
            ImGui::SameLine();
            ImGui::BeginDisabled(music == current);
            if (ImGui::Button("Use for this zone")) {
                for (size_t i = 0; i < steps.size(); ++i) {
                    if (steps[i].kind == "music" && steps[i].zone == zone) {
                        steps.erase(steps.begin() + i);
                        break;
                    }
                }
                Step s;
                s.kind = "music";
                s.zone = (int)zone;
                s.music = music;
                add_step(s);
                say("Zone " + std::to_string(zone) + " will play music " + std::to_string(music) + ".");
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::TextDisabled("now %ld", current);
        }

        ImGui::EndTabItem();
    }

    ImGui::EndTabBar();
    ImGui::End();
}

bool builder_picking() { return pickTarget != -2 || (floorTabOpen && brushOn); }

void builder_draw(const PcEditorHost& host, ImVec2 origin, ImVec2 size, int gameW, int gameH)
{
    if (gameW > 0 && gameH > 0) {
        ImDrawList* pdl = ImGui::GetWindowDrawList();
        float px = size.x / gameW, py = size.y / gameH;
        auto cross = [&](const int p[3], ImU32 c) {
            float sx, sy;
            if (scene_project(host, p[0], p[1], p[2], &sx, &sy)) {
                ImVec2 m(origin.x + sx * px, origin.y + sy * py);
                pdl->AddLine(ImVec2(m.x - 8, m.y), ImVec2(m.x + 8, m.y), c, 2.0f);
                pdl->AddLine(ImVec2(m.x, m.y - 8), ImVec2(m.x, m.y + 8), c, 2.0f);
                pdl->AddCircle(m, 5, c, 12, 1.5f);
            }
        };
        if (spotOn && pickTarget == -2) {
            cross(spot, IM_COL32(120, 220, 255, 220));
        }
        long zone = -1, room = -1;
        WalkMap wm;
        if (floorTabOpen && brushOn && current_room(&zone, &room) && (wm = walk_map()).ok) {
            const Step* st = paint_step(zone, room, false);
            pdl->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y), true);
            for (int sz = 0; sz < wm.h * 4; ++sz) {
                for (int sx = 0; sx < wm.w * 4; ++sx) {
                    int y;
                    if (!sub_y(wm, sx, sz, &y)) {
                        continue;
                    }
                    bool painted = false;
                    if (st != nullptr) {
                        auto it = st->cells.find({ sx, sz });
                        if (it != st->cells.end()) {
                            y = it->second;
                            painted = true;
                        }
                    }
                    bool wall = y == kWall;
                    int drawY = wall ? lastAshleyY : y;
                    float qx[4], qy[4];
                    static const int cx[4] = { 0, 32, 32, 0 }, cz[4] = { 0, 0, 32, 32 };
                    bool ok = true;
                    for (int k = 0; k < 4 && ok; ++k) {
                        ok = scene_project(host, sx * 32 + cx[k], drawY, sz * 32 + cz[k], &qx[k], &qy[k]);
                    }
                    if (!ok) {
                        continue;
                    }
                    ImVec2 q[4];
                    for (int k = 0; k < 4; ++k) {
                        q[k] = ImVec2(origin.x + qx[k] * px, origin.y + qy[k] * py);
                    }
                    ImU32 c;
                    if (wall) {
                        // only walls next to floor: the rest is the room's outside
                        int n;
                        bool edge = painted;
                        for (int d = 0; d < 4 && !edge; ++d) {
                            static const int ddx[4] = { 1, -1, 0, 0 }, ddz[4] = { 0, 0, 1, -1 };
                            edge = sub_y(wm, sx + ddx[d], sz + ddz[d], &n) && n != kWall;
                        }
                        if (!edge) {
                            continue;
                        }
                        c = IM_COL32(230, 60, 50, 110);
                    } else {
                        int d = y - lastAshleyY; // > 0 lower than Ashley
                        c = d > 8 ? IM_COL32(60, 120, 255, 90) : d < -8 ? IM_COL32(255, 160, 40, 100)
                                                                       : IM_COL32(80, 220, 110, 70);
                    }
                    pdl->AddQuadFilled(q[0], q[1], q[2], q[3], c);
                    if (painted) {
                        pdl->AddQuad(q[0], q[1], q[2], q[3], IM_COL32(255, 255, 255, 200), 1.0f);
                    }
                }
            }
            // the brush under the mouse, and painting
            ImVec2 m = ImGui::GetMousePos();
            bool inside = m.x >= origin.x && m.y >= origin.y && m.x < origin.x + size.x && m.y < origin.y + size.y;
            int p[3];
            if (inside && ImGui::IsWindowHovered()
                && scene_floor_at(host, (m.x - origin.x) / px, (m.y - origin.y) / py, lastAshleyY, p)) {
                int sx = p[0] >> 5, sz = p[2] >> 5;
                int x0 = brushSize == 1 ? sx : sx - brushSize / 2, z0 = brushSize == 1 ? sz : sz - brushSize / 2;
                float bx[4], by[4];
                int xs[4] = { x0, x0 + brushSize, x0 + brushSize, x0 }, zs[4] = { z0, z0, z0 + brushSize, z0 + brushSize };
                bool ok = true;
                for (int k = 0; k < 4 && ok; ++k) {
                    ok = scene_project(host, xs[k] * 32, p[1], zs[k] * 32, &bx[k], &by[k]);
                }
                if (ok) {
                    ImVec2 q[4];
                    for (int k = 0; k < 4; ++k) {
                        q[k] = ImVec2(origin.x + bx[k] * px, origin.y + by[k] * py);
                    }
                    pdl->AddQuad(q[0], q[1], q[2], q[3], IM_COL32(255, 240, 120, 255), 2.0f);
                }
                int y;
                if (ImGui::GetIO().KeyAlt && ImGui::IsMouseClicked(0)) {
                    if (sub_y(wm, sx, sz, &y) && y != kWall) {
                        brushY = y;
                    }
                } else if (ImGui::IsMouseDown(0) && !ImGui::GetIO().KeyAlt) {
                    paint_at(zone, room, sx, sz);
                }
            }
            pdl->PopClipRect();
        }
        if (pickTarget != -2) {
            if (pickTarget >= (int)steps.size()) {
                pickTarget = -2;
            } else if (ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsMouseClicked(1)) {
                pickTarget = -2;
            } else {
                ImVec2 m = ImGui::GetMousePos();
                bool inside = m.x >= origin.x && m.y >= origin.y && m.x < origin.x + size.x && m.y < origin.y + size.y;
                int p[3];
                if (inside && ImGui::IsWindowHovered()
                    && scene_floor_at(host, (m.x - origin.x) / px, (m.y - origin.y) / py, lastAshleyY, p)) {
                    cross(p, IM_COL32(255, 230, 90, 255));
                    char label[48];
                    snprintf(label, sizeof label, "%d, %d, %d", p[0], p[1], p[2]);
                    pdl->AddText(ImVec2(m.x + 12, m.y + 6), IM_COL32(255, 230, 90, 255), label);
                    if (ImGui::IsMouseClicked(0)) {
                        if (pickTarget == -1) {
                            memcpy(spot, p, sizeof spot);
                        } else {
                            memcpy(steps[pickTarget].at, p, sizeof p);
                            dirty = true;
                        }
                        pickTarget = -2;
                    }
                }
            }
        }
    }
    int i = hovered >= 0 ? hovered : selected;
    int count = 0;
    uintptr_t base = i >= 0 ? geometry(&count) : 0;
    if (base == 0 || i >= count || gameW <= 0 || gameH <= 0) {
        return;
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float kx = size.x / gameW, ky = size.y / gameH;
    ImU32 colour = IM_COL32(255, 196, 64, 230);
    dl->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y), true);
    int drawn = 0;
    polygons(base, i, [&](int c[4][3], int n) {
        static const int tri[] = { 0, 1, 1, 2, 2, 0 }, quad[] = { 0, 1, 1, 3, 3, 2, 2, 0 };
        const int* e = n == 4 ? quad : tri;
        int edges = n == 4 ? 4 : 3;
        if (++drawn > 4000) {
            return;
        }
        for (int k = 0; k < edges; ++k) {
            const int* a = c[e[k * 2]];
            const int* b = c[e[k * 2 + 1]];
            float ax, ay, bx, by;
            if (scene_project(host, a[0], a[1], a[2], &ax, &ay) && scene_project(host, b[0], b[1], b[2], &bx, &by)) {
                dl->AddLine(ImVec2(origin.x + ax * kx, origin.y + ay * ky), ImVec2(origin.x + bx * kx, origin.y + by * ky),
                    colour, 1.5f);
            }
        }
    });
    dl->PopClipRect();
}

} // namespace ed
