// Outliner and Details windows: the current room's objects as a list
// (actors, objects, chests, doors: the same objects as the markers, from
// scene_collect), and the selected one's main values with names.
//
// The selection is shared with the markers (by path). Every change made in
// Details is an edit (edits.cpp): undoable, kept by path, saved in layers.
// The fields are named paths into the game's data, so the same names work
// in a saved layer or a mod.

#include "editor_internal.h"

#include "imgui.h"

#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

namespace ed {

const char* const kOutliner = "Outliner";
const char* const kDetails = "Details";

namespace {

char filter[64];
bool openPending; // a double-click: open in the Inspector after the list

// A labelled number at a path, editable; a drag is one undo step.
void int_field(const char* label, const std::string& path)
{
    Location loc;
    long v;
    if (!resolve_path(path, &loc) || !loc.scalar || !read_num(path, &v)) {
        ImGui::TextDisabled("%s: -", label);
        return;
    }
    int iv = (int)v;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8);
    bool changed = ImGui::DragInt(label, &iv, 1.0f);
    if (ImGui::IsItemActivated()) {
        edit_group_begin();
    }
    if (changed) {
        edit_set(path, (uint64_t)(int64_t)iv);
    }
    if (ImGui::IsItemDeactivated()) {
        edit_group_end();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        ImGui::SetTooltip("%s\ndrag or double-click to change", path.c_str());
    }
}

// x, z of an entity's position; a change moves it as a drag on the Game
// panel does (y and the tile from the floor there).
void position_fields(const SceneObject& o)
{
    int xz[2] = { o.x, o.z };
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
    bool changed = ImGui::DragInt2("x, z", xz, 4.0f);
    // One undo step per drag: the group spans the whole drag.
    if (ImGui::IsItemActivated()) {
        edit_group_begin();
    }
    if (changed) {
        scene_move(o.entity, xz[0], xz[1]);
    }
    if (ImGui::IsItemDeactivated()) {
        edit_group_end();
    }
    ImGui::Text("y %d (from the floor)", o.y);
}

void actor_details(const SceneObject& o)
{
    static const struct {
        const char* label;
        const char* field;
    } stats[] = {
        { "HP", ".stats*.currentHP" },
        { "max HP", ".stats*.maxHP" },
        { "MP", ".stats*.currentMP" },
        { "max MP", ".stats*.maxMP" },
        { "Risk", ".stats*.risk" },
        { "STR", ".stats*.totalStrength" },
        { "INT", ".stats*.totalIntelligence" },
        { "AGL", ".stats*.totalAgility" },
    };
    ImGui::SeparatorText("Stats");
    for (const auto& s : stats) {
        int_field(s.label, o.path + s.field);
    }
}

void tile_fields(const std::string& x, const std::string& z)
{
    int_field("tile x", x);
    int_field("tile z", z);
}

} // namespace

void outliner_window(bool* show)
{
    if (!*show) {
        return;
    }
    if (!ImGui::Begin(kOutliner, show)) {
        ImGui::End();
        return;
    }
    std::vector<SceneObject> all;
    scene_collect(all);
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##filter", "filter (part of a name)", filter, sizeof filter);
    ImGui::BeginChild("list");
    std::string open;
    for (int k = 0; k < SK_KINDS; ++k) {
        std::vector<const SceneObject*> of;
        for (const SceneObject& o : all) {
            if (o.kind == k && (filter[0] == 0 || strcasestr(o.label.c_str(), filter) != nullptr)) {
                of.push_back(&o);
            }
        }
        char head[48];
        snprintf(head, sizeof head, "%s (%zu)###kind%d", kSceneKindNames[k], of.size(), k);
        ImGui::PushStyleColor(ImGuiCol_Text, kSceneKindColours[k]);
        bool expanded = ImGui::TreeNodeEx(head, ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_SpanAvailWidth);
        ImGui::PopStyleColor();
        if (!expanded) {
            continue;
        }
        for (const SceneObject* o : of) {
            bool sel = o->path == scene_selected();
            ImGui::PushID(o->path.c_str());
            if (ImGui::Selectable(o->label.c_str(), sel, ImGuiSelectableFlags_AllowDoubleClick)) {
                scene_select(o->path);
                if (ImGui::IsMouseDoubleClicked(0)) {
                    open = o->path;
                }
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                ImGui::SetTooltip("%s\nworld %d, %d, %d\ndouble-click: open in the Inspector", o->path.c_str(), o->x,
                    o->y, o->z);
            }
            ImGui::PopID();
        }
        ImGui::TreePop();
    }
    if (all.empty()) {
        ImGui::TextDisabled("No room loaded.");
    }
    ImGui::EndChild();
    ImGui::End();
    if (!open.empty()) {
        inspector_open(open.c_str());
    }
}

void details_window(bool* show)
{
    if (!*show) {
        return;
    }
    if (!ImGui::Begin(kDetails, show)) {
        ImGui::End();
        return;
    }
    std::vector<SceneObject> all;
    scene_collect(all);
    const SceneObject* o = nullptr;
    for (const SceneObject& s : all) {
        if (s.path == scene_selected()) {
            o = &s;
        }
    }
    if (o == nullptr) {
        ed::empty_state("Nothing selected. Pick something in the Outliner, or click a marker on the Game panel.");
        ImGui::End();
        return;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, kSceneKindColours[o->kind]);
    ImGui::TextUnformatted(o->label.c_str());
    ImGui::PopStyleColor();
    ImGui::TextDisabled("%s", o->path.c_str());
    if (ImGui::SmallButton("Open in the Inspector")) {
        inspector_open(o->path.c_str());
    }
    ImGui::SeparatorText("Position");
    if (!o->entity.empty()) {
        position_fields(*o);
    } else {
        ImGui::Text("world %d, %d, %d", o->x, o->y, o->z);
    }
    switch (o->kind) {
    case SK_ACTOR:
        actor_details(*o);
        break;
    case SK_CHEST:
        tile_fields(o->path + ".unk0", o->path + ".unk2");
        if (ImGui::SmallButton("Contents: the Room window")) {
            room_focus();
        }
        break;
    case SK_DOOR:
        tile_fields(o->path + ".triggerTile.x", o->path + ".triggerTile.z");
        ImGui::SeparatorText("Leads to");
        int_field("zone", o->path + ".zndId");
        int_field("room", o->path + ".mpdId");
        break;
    default:
        break;
    }
    ImGui::End();
}

} // namespace ed
