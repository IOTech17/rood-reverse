// Edits as commands: every change made in the editor is a command with the
// value before and after, so it can be undone and redone, listed, saved and
// applied again. Commands name their target by path (decomp names: see
// resolve_path), never by address, so a saved list stays meaningful across
// builds as long as the names exist.
//
// Saved file (one edit per line, JSON):
//   {"path": "vs_battle_actors[0]*.unk8", "value": 12}
// value is the raw number written (for float fields, its bits).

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
};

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

// Reads the one shape this file has: {"path": "...", "value": N}.
bool parse_line(const char* line, std::string* path, uint64_t* value)
{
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
        fprintf(f, "{\"path\": \"%s\", \"value\": %llu}\n", json_escape(e.path).c_str(),
            (unsigned long long)e.after);
    }
    fclose(f);
    message = "saved " + std::to_string(done.size()) + " edits to " + file;
}

void apply_saved()
{
    std::string file = edits_path();
    FILE* f = fopen(file.c_str(), "r");
    if (f == nullptr) {
        message = "no saved edits (" + file + ")";
        return;
    }
    char line[1024];
    int ok = 0, failed = 0;
    while (fgets(line, sizeof line, f) != nullptr) {
        std::string path;
        uint64_t value;
        if (parse_line(line, &path, &value)) {
            (edit_set(path, value) ? ok : failed)++;
        }
    }
    fclose(f);
    message = "applied " + std::to_string(ok) + " edits";
    if (failed) {
        message += ", " + std::to_string(failed) + " paths not found now";
    }
}

} // namespace

bool edit_set(const std::string& path, uint64_t raw)
{
    Location loc;
    uint64_t before;
    if (!resolve_path(path, &loc) || !read_raw(loc, &before) || !write_raw(loc, raw)) {
        return false;
    }
    done.push_back({ path, before, raw });
    undone.clear();
    return true;
}

void edits_undo()
{
    if (done.empty()) {
        return;
    }
    Edit e = done.back();
    done.pop_back();
    if (!write_path(e.path, e.before)) {
        message = "cannot undo " + e.path + " (not reachable now)";
    }
    undone.push_back(e);
}

void edits_redo()
{
    if (undone.empty()) {
        return;
    }
    Edit e = undone.back();
    undone.pop_back();
    if (!write_path(e.path, e.after)) {
        message = "cannot redo " + e.path + " (not reachable now)";
    }
    done.push_back(e);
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
