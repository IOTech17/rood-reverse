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
};

std::vector<Type> types;
std::vector<Global> globals;
std::string loadError;
bool loaded;

// Readable ranges from /proc/self/maps, refreshed at most once a second.
std::vector<std::pair<uintptr_t, uintptr_t>> ranges;
uint64_t rangesAt;

char filter[128];
int selected = -1;     // index in globals
std::vector<int> roots; // globals open in the Inspector, most recent first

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

// The value of a scalar as text (base, enum, pointer, bitfield).
std::string scalar_text(const Type* t, uintptr_t addr, int bitOffset, int bitSize)
{
    char buf[96];
    if (!readable(addr, t->size ? t->size : 1)) {
        return "<unreadable>";
    }
    uint64_t raw = read_uint(addr, t->size);
    if (bitSize > 0) {
        raw = (raw >> bitOffset) & ((bitSize >= 64) ? ~0ull : ((1ull << bitSize) - 1));
    }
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

std::string char_array_text(uintptr_t addr, uint32_t count)
{
    uint32_t n = std::min<uint32_t>(count, 64);
    if (!readable(addr, n)) {
        return "<unreadable>";
    }
    std::string s = "\"";
    for (uint32_t i = 0; i < n; ++i) {
        unsigned char c = ((const unsigned char*)addr)[i];
        if (c == 0) {
            break;
        }
        s += (c >= 32 && c < 127) ? (char)c : '.';
    }
    return s + "\"";
}

void node(const char* label, int typeId, uintptr_t addr, int bitOffset, int bitSize, int depth);

void children(const Type* t, uintptr_t addr, int depth)
{
    if (t->kind == K_STRUCT || t->kind == K_UNION) {
        for (const Member& m : t->members) {
            node(m.name.c_str(), m.type, addr + m.offset, m.bitOffset, m.bitSize, depth + 1);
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
                        node(l, t->target, addr + (uintptr_t)i * step, -1, 0, depth + 1);
                    }
                    ImGui::TreePop();
                }
            }
        } else {
            for (uint32_t i = 0; i < t->count; ++i) {
                char l[24];
                snprintf(l, sizeof l, "[%u]", i);
                node(l, t->target, addr + (uintptr_t)i * step, -1, 0, depth + 1);
            }
        }
    } else if (t->kind == K_PTR) {
        if (!readable(addr, 4)) {
            return;
        }
        uintptr_t p = (uintptr_t)read_uint(addr, t->size ? t->size : sizeof(void*));
        const Type* target = type_at(t->target);
        if (p != 0 && target->size > 0 && readable(p, target->size)) {
            node("*", t->target, p, -1, 0, depth + 1);
        }
    }
}

void node(const char* label, int typeId, uintptr_t addr, int bitOffset, int bitSize, int depth)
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
        ImGui::TextUnformatted(scalar_text(t, addr, bitOffset, bitSize).c_str());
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
        children(t, addr, depth);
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
    if (!ImGui::Begin(kInspector, show)) {
        ImGui::End();
        return;
    }
    if (roots.empty()) {
        ImGui::TextDisabled("Pick a global in the Globals window.");
        ImGui::End();
        return;
    }
    refresh_ranges();
    ImGuiTableFlags flags = ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV
        | ImGuiTableFlags_ScrollY;
    if (ImGui::BeginTable("tree", 4, flags)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 3.0f);
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableSetupColumn("Address", ImGuiTableColumnFlags_WidthFixed, 90.0f);
        ImGui::TableHeadersRow();
        for (int i : roots) {
            const Global& g = globals[i];
            node(g.name.c_str(), g.type, g.addr, -1, 0, 0);
        }
        ImGui::EndTable();
    }
    ImGui::End();
}

} // namespace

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
