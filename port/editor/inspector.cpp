// Generic inspector: every global of the game and of the port, shown through
// the types of the debug info (port/tools/typedb.py writes EXE.types). No
// structure is described by hand, so the view follows upstream's renames.
//
// Read-only for now: edits will go through the editor's commands (undo, data
// layers), not straight into memory.

#include "editor_internal.h"

#include "imgui.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

namespace ed {

const char* const kGlobals = "Globals";
const char* const kInspector = "Inspector";

namespace {

enum Kind { K_VOID, K_BASE, K_STRUCT, K_UNION, K_ENUM, K_PTR, K_ARRAY, K_FUNC };

struct Member {
    std::string name;
    uint32_t offset;
    int type;
    int bitOffset = -1, bitSize = 0;
};

struct Type {
    Kind kind = K_VOID;
    uint32_t size = 0;
    std::string name;  // base types: "s:int", "u:char", "f:float", "b:_Bool"
    int target = -1;   // ptr, array
    uint32_t count = 0; // array
    std::vector<Member> members;
    std::vector<std::pair<int64_t, std::string>> enumerators;
};

struct Global {
    std::string name;
    uintptr_t addr;
    int type;
    uint32_t ps1 = 0; // its address in the PS1 build (0: port only)
};

std::vector<Type> types;
std::vector<Global> globals;
std::vector<std::pair<std::string, uint32_t>> ps1Names;

// The PS1 side: PCSX-Redux's RAM written by the bridge (bot.py --emu
// --emu-ram FILE): 2 MiB then the frame. Reread when the file changes.
std::string ps1Path;
std::vector<uint8_t> ps1Ram;
long ps1Frame = -1;
uint64_t ps1CheckedAt;
SDL_Time ps1Mtime;
bool showPs1 = true;
bool focusRequested; // a path was opened: bring the Inspector forward

void refresh_ps1()
{
    uint64_t now = SDL_GetTicks();
    if (now - ps1CheckedAt < 500) {
        return;
    }
    ps1CheckedAt = now;
    if (ps1Path.empty()) {
        const char* env = SDL_getenv("VS_EDITOR_PS1_RAM");
        if (env != nullptr) {
            ps1Path = env;
        } else {
            char exe[4096];
            ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
            exe[n > 0 ? n : 0] = 0;
            std::string d(exe);
            ps1Path = d.substr(0, d.rfind('/')) + "/qa/emu/ps1ram.bin";
        }
    }
    SDL_PathInfo info;
    if (!SDL_GetPathInfo(ps1Path.c_str(), &info) || info.size != 0x200004) {
        return;
    }
    if (info.modify_time == ps1Mtime) {
        return;
    }
    FILE* f = fopen(ps1Path.c_str(), "rb");
    if (f == nullptr) {
        return;
    }
    std::vector<uint8_t> buf(0x200004);
    if (fread(buf.data(), 1, buf.size(), f) == buf.size()) {
        ps1Frame = buf[0x200000] | (buf[0x200001] << 8) | (buf[0x200002] << 16);
        buf.resize(0x200000);
        ps1Ram.swap(buf);
        ps1Mtime = info.modify_time;
    }
    fclose(f);
}

bool ps1_ok(uint32_t addr, uint32_t size)
{
    uint32_t o = addr & 0x1FFFFFFF; // kuseg/kseg0/kseg1 mirrors
    return !ps1Ram.empty() && addr != 0 && o < 0x200000 && o + size <= 0x200000;
}

uint64_t ps1_read(uint32_t addr, uint32_t size)
{
    uint64_t v = 0;
    memcpy(&v, &ps1Ram[addr & 0x1FFFFF], size > 8 ? 8 : size); // little-endian like the PS1
    return v;
}
std::string loadError;
bool loaded;

// Readable ranges from /proc/self/maps, refreshed at most once a second.
std::vector<std::pair<uintptr_t, uintptr_t>> ranges;
uint64_t rangesAt;

char filter[128];
int selected = -1;     // index in globals
std::vector<int> roots; // globals open in the Inspector, most recent first
std::vector<std::string> pathRoots; // paths open in the Inspector (a picked marker)

std::vector<std::string> split_tabs(const char* line)
{
    std::vector<std::string> f;
    const char* s = line;
    for (;;) {
        const char* t = strchr(s, '\t');
        if (t == nullptr) {
            size_t n = strcspn(s, "\r\n");
            f.emplace_back(s, n);
            return f;
        }
        f.emplace_back(s, (size_t)(t - s));
        s = t + 1;
    }
}

void load()
{
    loaded = true;
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) {
        loadError = "cannot find the executable";
        return;
    }
    exe[n] = 0;
    std::string path = std::string(exe) + ".types";
    FILE* f = fopen(path.c_str(), "r");
    if (f == nullptr) {
        loadError = path + " is missing: run port/tools/typedb.py on the executable";
        return;
    }
    static const std::unordered_map<std::string, Kind> kinds = {
        { "void", K_VOID }, { "base", K_BASE }, { "struct", K_STRUCT }, { "union", K_UNION },
        { "enum", K_ENUM }, { "ptr", K_PTR }, { "array", K_ARRAY }, { "func", K_FUNC },
    };
    char line[1024];
    while (fgets(line, sizeof line, f) != nullptr) {
        std::vector<std::string> v = split_tabs(line);
        if (v[0] == "T" && v.size() >= 5) {
            size_t id = strtoul(v[1].c_str(), nullptr, 10);
            if (id >= types.size()) {
                types.resize(id + 1);
            }
            Type& t = types[id];
            auto k = kinds.find(v[2]);
            t.kind = k != kinds.end() ? k->second : K_VOID;
            t.size = strtoul(v[3].c_str(), nullptr, 10);
            t.name = v[4];
            if (v.size() >= 6) {
                t.target = atoi(v[5].c_str());
            }
            if (v.size() >= 7) {
                t.count = strtoul(v[6].c_str(), nullptr, 10);
            }
        } else if (v[0] == "M" && v.size() >= 5) {
            size_t id = strtoul(v[1].c_str(), nullptr, 10);
            if (id >= types.size()) {
                types.resize(id + 1);
            }
            Member m;
            m.name = v[2];
            m.offset = strtoul(v[3].c_str(), nullptr, 10);
            m.type = atoi(v[4].c_str());
            if (v.size() >= 7) {
                m.bitOffset = atoi(v[5].c_str());
                m.bitSize = atoi(v[6].c_str());
            }
            types[id].members.push_back(m);
        } else if (v[0] == "E" && v.size() >= 4) {
            size_t id = strtoul(v[1].c_str(), nullptr, 10);
            if (id >= types.size()) {
                types.resize(id + 1);
            }
            types[id].enumerators.emplace_back(strtoll(v[2].c_str(), nullptr, 10), v[3]);
        } else if (v[0] == "P" && v.size() >= 3) {
            ps1Names.emplace_back(v[1], (uint32_t)strtoul(v[2].c_str(), nullptr, 10));
        } else if (v[0] == "G" && v.size() >= 4) {
            globals.push_back({ v[1], (uintptr_t)strtoull(v[2].c_str(), nullptr, 10), atoi(v[3].c_str()) });
        }
    }
    fclose(f);
    // Array sizes come from their element type.
    for (int pass = 0; pass < 4; ++pass) {
        for (Type& t : types) {
            if (t.kind == K_ARRAY && t.target >= 0 && (size_t)t.target < types.size()) {
                t.size = types[t.target].size * t.count;
            }
        }
    }
    std::sort(globals.begin(), globals.end(), [](const Global& a, const Global& b) { return a.name < b.name; });
    std::unordered_map<std::string, uint32_t> byName(ps1Names.begin(), ps1Names.end());
    for (Global& g : globals) {
        auto it = byName.find(g.name);
        if (it != byName.end()) {
            g.ps1 = it->second;
        }
    }
}

// An unsigned byte type (the "+N" path step), added once if none exists.
int byte_type()
{
    for (size_t i = 0; i < types.size(); ++i) {
        if (types[i].kind == K_BASE && types[i].size == 1 && types[i].name.rfind("u:", 0) == 0) {
            return (int)i;
        }
    }
    Type t;
    t.kind = K_BASE;
    t.size = 1;
    t.name = "u:unsigned char";
    types.push_back(t);
    return (int)types.size() - 1;
}

const Type* type_at(int id)
{
    static const Type none;
    return (id >= 0 && (size_t)id < types.size()) ? &types[id] : &none;
}

std::string type_name(int id, int depth = 0)
{
    const Type* t = type_at(id);
    switch (t->kind) {
    case K_BASE: {
        size_t c = t->name.find(':');
        return c == std::string::npos ? t->name : t->name.substr(c + 1);
    }
    case K_STRUCT:
        return t->name.empty() ? "struct {...}" : t->name;
    case K_UNION:
        return t->name.empty() ? "union {...}" : t->name;
    case K_ENUM:
        return t->name.empty() ? "enum" : t->name;
    case K_PTR:
        return depth > 4 ? "*" : type_name(t->target, depth + 1) + "*";
    case K_ARRAY:
        return type_name(t->target, depth + 1) + "[" + std::to_string(t->count) + "]";
    case K_FUNC:
        return "function";
    default:
        return "void";
    }
}

void refresh_ranges()
{
    uint64_t now = SDL_GetTicks();
    if (!ranges.empty() && now - rangesAt < 1000) {
        return;
    }
    rangesAt = now;
    ranges.clear();
    FILE* f = fopen("/proc/self/maps", "r");
    if (f == nullptr) {
        return;
    }
    char line[512];
    while (fgets(line, sizeof line, f) != nullptr) {
        unsigned long long a, b;
        char perms[8];
        if (sscanf(line, "%llx-%llx %7s", &a, &b, perms) == 3 && perms[0] == 'r') {
            ranges.emplace_back((uintptr_t)a, (uintptr_t)b);
        }
    }
    fclose(f);
}

uint64_t read_uint(uintptr_t addr, uint32_t size)
{
    uint64_t v = 0;
    memcpy(&v, (const void*)addr, size > 8 ? 8 : size); // little-endian host
    return v;
}

int64_t sign_extend(uint64_t v, uint32_t bits)
{
    if (bits == 0 || bits >= 64) {
        return (int64_t)v;
    }
    uint64_t m = 1ull << (bits - 1);
    v &= (1ull << bits) - 1;
    return (int64_t)((v ^ m) - m);
}

bool is_char(const Type* t) { return t->kind == K_BASE && t->size == 1 && t->name.find("char") != std::string::npos; }

std::string enum_name(const Type* t, int64_t v)
{
    for (const auto& e : t->enumerators) {
        if (e.first == v) {
            return e.second;
        }
    }
    return std::to_string(v);
}

std::string format_raw(const Type* t, uint64_t raw, int bitSize);

uint64_t bits_of(uint64_t raw, int bitOffset, int bitSize)
{
    return bitSize > 0 ? (raw >> bitOffset) & ((bitSize >= 64) ? ~0ull : ((1ull << bitSize) - 1)) : raw;
}

// The value of a scalar as text (base, enum, pointer, bitfield).
std::string scalar_text(const Type* t, uintptr_t addr, int bitOffset, int bitSize)
{
    if (!readable(addr, t->size ? t->size : 1)) {
        return "<unreadable>";
    }
    return format_raw(t, bits_of(read_uint(addr, t->size), bitOffset, bitSize), bitSize);
}

std::string format_raw(const Type* t, uint64_t raw, int bitSize)
{
    char buf[96];
    if (t->kind == K_PTR) {
        snprintf(buf, sizeof buf, "0x%08llX", (unsigned long long)raw);
        return buf;
    }
    if (t->kind == K_ENUM) {
        return enum_name(t, sign_extend(raw, bitSize ? bitSize : t->size * 8));
    }
    char enc = t->name.empty() ? 'u' : t->name[0];
    if (enc == 'f') {
        if (t->size == 4) {
            float x;
            memcpy(&x, &raw, 4);
            snprintf(buf, sizeof buf, "%g", x);
        } else {
            double x;
            memcpy(&x, &raw, 8);
            snprintf(buf, sizeof buf, "%g", x);
        }
    } else if (enc == 's') {
        int64_t s = sign_extend(raw, bitSize ? bitSize : t->size * 8);
        snprintf(buf, sizeof buf, "%lld (0x%llX)", (long long)s, (unsigned long long)raw);
    } else if (enc == 'b') {
        return raw ? "true" : "false";
    } else {
        snprintf(buf, sizeof buf, "%llu (0x%llX)", (unsigned long long)raw, (unsigned long long)raw);
    }
    return buf;
}

std::string char_array_text(uintptr_t addr, uint32_t count, bool ps1 = false)
{
    uint32_t n = std::min<uint32_t>(count, 64);
    if (ps1 ? !ps1_ok((uint32_t)addr, n) : !readable(addr, n)) {
        return "<unreadable>";
    }
    std::string s = "\"";
    for (uint32_t i = 0; i < n; ++i) {
        unsigned char c = ps1 ? ps1Ram[(addr + i) & 0x1FFFFF] : ((const unsigned char*)addr)[i];
        if (c == 0) {
            break;
        }
        s += (c >= 32 && c < 127) ? (char)c : '.';
    }
    return s + "\"";
}

// Editing a value: double-click it, type a number (decimal or 0x hex, a
// float for float fields, an enumerator name), Enter. The change goes
// through the editor's commands (undo, saved edits), by path, not address.
std::string editingPath;
char editBuf[64];

bool parse_value(const Type* t, const char* text, uint64_t* raw)
{
    while (*text == ' ') {
        ++text;
    }
    if (*text == 0) {
        return false;
    }
    if (t->kind == K_ENUM) {
        for (const auto& e : t->enumerators) {
            if (e.second == text) {
                *raw = (uint64_t)e.first;
                return true;
            }
        }
    }
    if (t->kind == K_BASE && !t->name.empty() && t->name[0] == 'f') {
        char* end;
        double d = strtod(text, &end);
        if (end == text) {
            return false;
        }
        if (t->size == 4) {
            float f = (float)d;
            uint32_t u;
            memcpy(&u, &f, 4);
            *raw = u;
        } else {
            memcpy(raw, &d, 8);
        }
        return true;
    }
    if (strcmp(text, "true") == 0 || strcmp(text, "false") == 0) {
        *raw = text[0] == 't';
        return true;
    }
    char* end;
    long long v = strtoll(text, &end, 0);
    if (end == text) {
        unsigned long long u = strtoull(text, &end, 0);
        if (end == text) {
            return false;
        }
        v = (long long)u;
    }
    *raw = (uint64_t)v;
    return true;
}

void value_cell(const std::string& path, const Type* t, uintptr_t addr, int bitOffset, int bitSize)
{
    bool editable = t->kind == K_BASE || t->kind == K_ENUM;
    if (editable && editingPath == path) {
        ImGui::SetNextItemWidth(-1);
        ImGui::SetKeyboardFocusHere();
        if (ImGui::InputText("##edit", editBuf, sizeof editBuf,
                ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll)) {
            uint64_t raw;
            if (parse_value(t, editBuf, &raw)) {
                edit_set(path, raw);
            }
            editingPath.clear();
        } else if (ImGui::IsKeyPressed(ImGuiKey_Escape) || (!ImGui::IsItemActive() && ImGui::IsMouseClicked(0)
                       && !ImGui::IsItemHovered())) {
            editingPath.clear();
        }
        return;
    }
    std::string text = scalar_text(t, addr, bitOffset, bitSize);
    if (editable) {
        ImGui::Selectable(text.c_str(), false, ImGuiSelectableFlags_AllowDoubleClick);
        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0)) {
            editingPath = path;
            uint64_t raw = 0;
            Location loc;
            if (resolve_path(path, &loc) && read_raw(loc, &raw)) {
                const char* enc = t->name.c_str();
                if (t->kind == K_BASE && enc[0] == 'f') {
                    snprintf(editBuf, sizeof editBuf, "%s", text.c_str());
                } else if (t->kind == K_BASE && enc[0] == 's') {
                    snprintf(editBuf, sizeof editBuf, "%lld",
                        (long long)sign_extend(raw, bitSize ? bitSize : t->size * 8));
                } else {
                    snprintf(editBuf, sizeof editBuf, "%llu", (unsigned long long)raw);
                }
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s\ndouble-click to edit", path.c_str());
        }
    } else {
        ImGui::TextUnformatted(text.c_str());
    }
}

void node(const char* label, const std::string& path, int typeId, uintptr_t addr, uint32_t ps1, int bitOffset,
    int bitSize, int depth);

bool ps1_active() { return showPs1 && !ps1Ram.empty(); }

// The PS1 value beside the port's; red when a number differs (pointers
// differ by nature and are only shown).
void ps1_cell(const Type* t, uintptr_t addr, uint32_t ps1, int bitOffset, int bitSize, bool compound)
{
    if (ps1 == 0) {
        if (!compound) {
            ImGui::TextDisabled("-");
        }
        return;
    }
    if (t->kind == K_ARRAY && is_char(type_at(t->target))) {
        std::string a = char_array_text(addr, t->count), b = char_array_text(ps1, t->count, true);
        if (a != b) {
            ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "%s", b.c_str());
        } else {
            ImGui::TextDisabled("%s", b.c_str());
        }
        return;
    }
    if (compound) {
        return;
    }
    uint32_t size = t->size ? t->size : 1;
    if (!ps1_ok(ps1, size)) {
        ImGui::TextDisabled("<outside RAM>");
        return;
    }
    uint64_t q = bits_of(ps1_read(ps1, size), bitOffset, bitSize);
    std::string text = format_raw(t, q, bitSize);
    bool differs = t->kind != K_PTR && readable(addr, size)
        && bits_of(read_uint(addr, size), bitOffset, bitSize) != q;
    if (differs) {
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "%s", text.c_str());
    } else {
        ImGui::TextDisabled("%s", text.c_str());
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("PCSX-Redux RAM at %08X (frame %ld)", ps1, ps1Frame);
    }
}

// ps1: the same value's address in PCSX-Redux's RAM (0: none).
void children(const Type* t, const std::string& path, uintptr_t addr, uint32_t ps1, int depth)
{
    if (t->kind == K_STRUCT || t->kind == K_UNION) {
        for (const Member& m : t->members) {
            node(m.name.c_str(), path + "." + m.name, m.type, addr + m.offset, ps1 ? ps1 + m.offset : 0, m.bitOffset,
                m.bitSize, depth + 1);
        }
    } else if (t->kind == K_ARRAY) {
        const Type* e = type_at(t->target);
        uint32_t step = e->size;
        // Long arrays in groups of 100, so a 4096-entry table stays usable.
        if (t->count > 100) {
            for (uint32_t g = 0; g < t->count; g += 100) {
                uint32_t end = std::min(t->count, g + 100);
                char label[48];
                snprintf(label, sizeof label, "[%u..%u]", g, end - 1);
                if (ImGui::TreeNode((void*)(addr + (uintptr_t)g * step + 1), "%s", label)) {
                    for (uint32_t i = g; i < end; ++i) {
                        char l[24];
                        snprintf(l, sizeof l, "[%u]", i);
                        node(l, path + l, t->target, addr + (uintptr_t)i * step, ps1 ? ps1 + i * step : 0, -1, 0,
                            depth + 1);
                    }
                    ImGui::TreePop();
                }
            }
        } else {
            for (uint32_t i = 0; i < t->count; ++i) {
                char l[24];
                snprintf(l, sizeof l, "[%u]", i);
                node(l, path + l, t->target, addr + (uintptr_t)i * step, ps1 ? ps1 + i * step : 0, -1, 0, depth + 1);
            }
        }
    } else if (t->kind == K_PTR) {
        const Type* target = type_at(t->target);
        uintptr_t p = readable(addr, 4) ? (uintptr_t)read_uint(addr, t->size ? t->size : sizeof(void*)) : 0;
        uint32_t q = ps1 && ps1_ok(ps1, 4) ? (uint32_t)ps1_read(ps1, 4) : 0;
        if (q != 0 && !ps1_ok(q, target->size ? target->size : 1)) {
            q = 0;
        }
        if (p != 0 && target->size > 0 && readable(p, target->size)) {
            node("*", path + "*", t->target, p, q, -1, 0, depth + 1);
        }
    }
}

void node(const char* label, const std::string& path, int typeId, uintptr_t addr, uint32_t ps1, int bitOffset,
    int bitSize, int depth)
{
    const Type* t = type_at(typeId);
    if (depth > 24) {
        ImGui::BulletText("%s ...", label);
        return;
    }
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    bool compound = t->kind == K_STRUCT || t->kind == K_UNION || (t->kind == K_ARRAY && !is_char(type_at(t->target)));
    bool pointer = t->kind == K_PTR && type_at(t->target)->size > 0 && type_at(t->target)->kind != K_FUNC;
    bool open = false;
    ImGui::PushID((void*)(addr ^ ((uintptr_t)typeId << 20) ^ (uintptr_t)(bitOffset + 1)));
    // A picked global opens; VS_EDITOR_EXPAND=N (QA) opens N levels.
    static const int expand = SDL_getenv("VS_EDITOR_EXPAND") ? atoi(SDL_getenv("VS_EDITOR_EXPAND")) : 1;
    if (depth < expand) {
        ImGui::SetNextItemOpen(true, ImGuiCond_Once);
    }
    if (compound || pointer) {
        open = ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_SpanFullWidth);
    } else {
        ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen
                | ImGuiTreeNodeFlags_SpanFullWidth);
    }
    ImGui::TableNextColumn();
    if (t->kind == K_ARRAY && is_char(type_at(t->target))) {
        ImGui::TextUnformatted(char_array_text(addr, t->count).c_str());
    } else if (!compound) {
        value_cell(path, t, addr, bitOffset, bitSize);
    }
    if (ps1_active()) {
        ImGui::TableNextColumn();
        ps1_cell(t, addr, ps1, bitOffset, bitSize, compound);
    }
    ImGui::TableNextColumn();
    ImGui::TextDisabled("%s", type_name(typeId).c_str());
    ImGui::TableNextColumn();
    if (bitSize > 0) {
        ImGui::TextDisabled("%08llX:%d", (unsigned long long)addr, bitOffset);
    } else {
        ImGui::TextDisabled("%08llX", (unsigned long long)addr);
    }
    if (open) {
        children(t, path, addr, ps1, depth);
        ImGui::TreePop();
    }
    ImGui::PopID();
}

void globals_window(bool* show)
{
    if (!ImGui::Begin(kGlobals, show)) {
        ImGui::End();
        return;
    }
    if (!loadError.empty()) {
        ImGui::TextWrapped("%s", loadError.c_str());
        ImGui::End();
        return;
    }
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##filter", "filter (part of a name)", filter, sizeof filter);
    std::vector<int> shown;
    for (size_t i = 0; i < globals.size(); ++i) {
        if (filter[0] == 0 || SDL_strcasestr(globals[i].name.c_str(), filter) != nullptr) {
            shown.push_back((int)i);
        }
    }
    ImGui::TextDisabled("%zu of %zu globals", shown.size(), globals.size());
    if (ImGui::BeginChild("list")) {
        ImGuiListClipper clip;
        clip.Begin((int)shown.size());
        while (clip.Step()) {
            for (int r = clip.DisplayStart; r < clip.DisplayEnd; ++r) {
                int i = shown[r];
                if (ImGui::Selectable(globals[i].name.c_str(), selected == i)) {
                    selected = i;
                    roots.erase(std::remove(roots.begin(), roots.end(), i), roots.end());
                    roots.insert(roots.begin(), i);
                    if (roots.size() > 8) {
                        roots.resize(8);
                    }
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("%s  at %08llX", type_name(globals[i].type).c_str(),
                        (unsigned long long)globals[i].addr);
                }
            }
        }
    }
    ImGui::EndChild();
    ImGui::End();
}

void inspector_window(bool* show)
{
    if (focusRequested) {
        ImGui::SetNextWindowFocus();
        focusRequested = false;
    }
    if (!ImGui::Begin(kInspector, show)) {
        ImGui::End();
        return;
    }
    if (roots.empty() && pathRoots.empty()) {
        ImGui::TextDisabled("Pick a global in the Globals window.");
        ImGui::End();
        return;
    }
    refresh_ranges();
    refresh_ps1();
    if (!ps1Ram.empty()) {
        ImGui::Checkbox("PS1 column", &showPs1);
        ImGui::SameLine();
        ImGui::TextDisabled("PCSX-Redux RAM, frame %ld (%s)", ps1Frame, ps1Path.c_str());
    } else {
        ImGui::TextDisabled("PS1 column: no RAM dump (bot.py --emu --emu-ram %s)", ps1Path.c_str());
    }
    ImGuiTableFlags flags = ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV
        | ImGuiTableFlags_ScrollY;
    if (ImGui::BeginTable(ps1_active() ? "tree5" : "tree", ps1_active() ? 5 : 4, flags)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 3.0f);
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        if (ps1_active()) {
            ImGui::TableSetupColumn("PS1", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        }
        ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableSetupColumn("Address", ImGuiTableColumnFlags_WidthFixed, 90.0f);
        ImGui::TableHeadersRow();
        for (const std::string& p : pathRoots) {
            Location loc;
            if (resolve_path(p, &loc)) {
                node(p.c_str(), p, loc.type, loc.addr, 0, loc.bitOffset, loc.bitSize, 0);
            } else {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s (gone)", p.c_str());
            }
        }
        for (int i : roots) {
            const Global& g = globals[i];
            node(g.name.c_str(), g.name, g.type, g.addr, g.ps1, -1, 0, 0);
        }
        ImGui::EndTable();
    }
    ImGui::End();
}

} // namespace

// Paths: a global's name, then ".member", "[index]" and "*" (follow the
// pointer), e.g. vs_battle_actors[0]*.unk8 . Resolved against the live
// memory each time, so a path stays valid when the game moves things.
bool resolve_path(const std::string& path, Location* out)
{
    if (!loaded) {
        load();
    }
    size_t i = path.find_first_of(".[*+");
    std::string root = path.substr(0, i);
    const Global* g = nullptr;
    for (const Global& x : globals) {
        if (x.name == root) {
            g = &x;
            break;
        }
    }
    if (g == nullptr) {
        return false;
    }
    uintptr_t addr = g->addr;
    int type = g->type;
    int bitOffset = -1, bitSize = 0;
    while (i != std::string::npos && i < path.size()) {
        const Type* t = type_at(type);
        if (bitSize > 0) {
            return false; // nothing below a bitfield
        }
        if (path[i] == '.') {
            size_t j = path.find_first_of(".[*+", i + 1);
            std::string name = path.substr(i + 1, j == std::string::npos ? std::string::npos : j - i - 1);
            const Member* m = nullptr;
            if (t->kind == K_STRUCT || t->kind == K_UNION) {
                for (const Member& x : t->members) {
                    if (x.name == name) {
                        m = &x;
                        break;
                    }
                }
            }
            if (m == nullptr) {
                return false;
            }
            addr += m->offset;
            type = m->type;
            bitOffset = m->bitOffset;
            bitSize = m->bitSize;
            i = j;
        } else if (path[i] == '[') {
            size_t j = path.find(']', i);
            if (j == std::string::npos || (t->kind != K_ARRAY && t->kind != K_PTR)) {
                return false;
            }
            unsigned long idx = strtoul(path.c_str() + i + 1, nullptr, 0);
            if (t->kind == K_PTR) { // p[i]: element i of the array p points to
                if (!readable(addr, t->size)) {
                    return false;
                }
                addr = (uintptr_t)read_uint(addr, t->size);
            } else if (idx >= t->count) {
                return false;
            }
            addr += (uintptr_t)idx * type_at(t->target)->size;
            type = t->target;
            i = j + 1;
        } else if (path[i] == '+') { // +N: the byte N bytes further (flag tables)
            size_t j = path.find_first_of(".[*+", i + 1);
            addr += strtoul(path.c_str() + i + 1, nullptr, 0);
            type = byte_type();
            i = j;
        } else { // '*'
            if (t->kind != K_PTR || !readable(addr, t->size)) {
                return false;
            }
            addr = (uintptr_t)read_uint(addr, t->size);
            type = t->target;
            i = i + 1;
        }
    }
    const Type* t = type_at(type);
    out->addr = addr;
    out->size = t->size;
    out->bitOffset = bitOffset;
    out->bitSize = bitSize;
    out->scalar = t->kind == K_BASE || t->kind == K_ENUM;
    out->type = type;
    return readable(addr, t->size ? t->size : 1);
}

bool read_raw(const Location& loc, uint64_t* raw)
{
    if (!loc.scalar || loc.size == 0 || loc.size > 8 || !readable(loc.addr, loc.size)) {
        return false;
    }
    uint64_t v = read_uint(loc.addr, loc.size);
    if (loc.bitSize > 0) {
        v = (v >> loc.bitOffset) & ((loc.bitSize >= 64) ? ~0ull : ((1ull << loc.bitSize) - 1));
    }
    *raw = v;
    return true;
}

bool write_raw(const Location& loc, uint64_t raw)
{
    if (!loc.scalar || loc.size == 0 || loc.size > 8 || !readable(loc.addr, loc.size)) {
        return false;
    }
    uint64_t v = raw;
    if (loc.bitSize > 0) {
        uint64_t mask = ((loc.bitSize >= 64) ? ~0ull : ((1ull << loc.bitSize) - 1)) << loc.bitOffset;
        v = (read_uint(loc.addr, loc.size) & ~mask) | ((raw << loc.bitOffset) & mask);
    }
    memcpy((void*)loc.addr, &v, loc.size); // little-endian host
    preview_dirty();
    return true;
}

bool readable(uintptr_t addr, size_t size)
{
    if (addr == 0 || addr + size < addr) {
        return false;
    }
    refresh_ranges();
    for (const auto& r : ranges) {
        if (addr >= r.first && addr + size <= r.second) {
            return true;
        }
    }
    return false;
}

void inspector_open(const char* name)
{
    if (!loaded) {
        load();
    }
    for (size_t i = 0; i < globals.size(); ++i) {
        if (globals[i].name == name) {
            roots.erase(std::remove(roots.begin(), roots.end(), (int)i), roots.end());
            roots.insert(roots.begin(), (int)i);
            selected = (int)i;
            return;
        }
    }
    // Not a global: a path (vs_battle_actors[0]*.stats), shown first.
    std::string p(name);
    pathRoots.erase(std::remove(pathRoots.begin(), pathRoots.end(), p), pathRoots.end());
    pathRoots.insert(pathRoots.begin(), p);
    if (pathRoots.size() > 4) {
        pathRoots.resize(4);
    }
    focusRequested = true;
}

void inspector_windows(bool* showGlobals, bool* showInspector)
{
    if (!loaded) {
        load();
    }
    if (*showGlobals) {
        globals_window(showGlobals);
    }
    if (*showInspector) {
        inspector_window(showInspector);
    }
}

} // namespace ed
