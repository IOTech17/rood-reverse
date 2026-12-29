// The room's light (MPD lighting section, 2EA3C.c LightingSection): a
// default colour and coloured floor triangles; an actor or object takes
// the colour of the floor point it stands on (func_80098B38, called by
// 49EB8.c when it draws them). The room's own polygons have their light
// baked in their vertex colours: that is the renderer's part.
//
// Layout (2EA3C.c): CVECTOR defaultColor; int count0, count1; then
// count0 + count1 LightingTri of 32 bytes: DVECTOR min, max (x, z bounds),
// v0, v1, v2 (x, z), CVECTOR c0, c1, c2. count0 triangles light the floor
// layer 0, the rest layer 1. The section is a void* in the room data, so
// its bytes are reached as vs_battle_roomData.lightingSection*+N: edits
// stay paths, saved with the room like any other.

#include "editor_internal.h"

#include "imgui.h"

#include <stdio.h>
#include <string.h>

#include <string>

namespace ed {

namespace {

const char* const kSection = "vs_battle_roomData.lightingSection*";
const int kHeader = 12, kTri = 32, kColours = 20;
int hoveredTri = -1; // from the markers: highlighted in the list

std::string byte_path(long offset) { return std::string(kSection) + "+" + std::to_string(offset); }

// The section's address, or 0.
uintptr_t section(long* count0, long* count1)
{
    Location loc;
    if (!resolve_path(kSection + std::string("+0"), &loc) || !readable(loc.addr, kHeader)) {
        return 0;
    }
    int32_t c[2];
    memcpy(c, (const void*)(loc.addr + 4), sizeof c);
    if (c[0] < 0 || c[1] < 0 || c[0] + c[1] > 4096 || !readable(loc.addr, kHeader + (size_t)(c[0] + c[1]) * kTri)) {
        return 0;
    }
    *count0 = c[0];
    *count1 = c[1];
    return loc.addr;
}

// A colour picker on 3 bytes of the section; one drag = one undo step.
void colour(const char* id, uintptr_t base, long offset)
{
    const unsigned char* b = (const unsigned char*)(base + offset);
    float c[3] = { b[0] / 255.0f, b[1] / 255.0f, b[2] / 255.0f };
    bool changed = ImGui::ColorEdit3(id, c, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_Uint8);
    if (ImGui::IsItemActivated()) {
        edit_group_begin();
    }
    if (changed) {
        for (int k = 0; k < 3; ++k) {
            int v = (int)(c[k] * 255.0f + 0.5f);
            if (v != b[k]) {
                edit_set(byte_path(offset + k), (uint64_t)v);
            }
        }
    }
    if (ImGui::IsItemDeactivated()) {
        edit_group_end();
    }
}

} // namespace

void lights_ui()
{
    long n0, n1;
    uintptr_t base = section(&n0, &n1);
    if (base == 0) {
        ImGui::TextDisabled("No light data in this room.");
        return;
    }
    if (!ImGui::CollapsingHeader("Light", ImGuiTreeNodeFlags_DefaultOpen)) {
        return;
    }
    colour("##default", base, 0);
    ImGui::SameLine();
    ImGui::Text("Default colour   %ld + %ld floor triangles", n0, n1);
    ImGui::TextDisabled("Characters and objects take the colour of the floor under them.");
    if (ImGui::BeginTable("tris", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
        for (long i = 0; i < n0 + n1 && i < 512; ++i) {
            long at = kHeader + i * kTri;
            const int16_t* p = (const int16_t*)(base + at);
            ImGui::TableNextRow();
            if (i == hoveredTri) {
                ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, IM_COL32(90, 90, 30, 200));
            }
            ImGui::TableNextColumn();
            ImGui::Text("%ld%s", i, i >= n0 ? " (upper)" : "");
            ImGui::TableNextColumn();
            ImGui::PushID((int)i);
            for (int k = 0; k < 3; ++k) {
                char id[8];
                snprintf(id, sizeof id, "##c%d", k);
                colour(id, base, at + kColours + k * 4);
                if (k < 2) {
                    ImGui::SameLine();
                }
            }
            ImGui::PopID();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("x %d..%d  z %d..%d", p[0], p[2], p[1], p[3]);
        }
        ImGui::EndTable();
    }
}

int lights_count() // 0 when the room has none
{
    long n0, n1;
    return section(&n0, &n1) ? (int)(n0 + n1) : 0;
}

// Triangle i: its floor points (x, z) and colours (RGB); false past the end.
bool lights_triangle(int i, int xz[6], unsigned char rgb[9], bool* upper)
{
    long n0, n1;
    uintptr_t base = section(&n0, &n1);
    if (base == 0 || i < 0 || i >= n0 + n1) {
        return false;
    }
    const unsigned char* t = (const unsigned char*)(base + kHeader + (long)i * kTri);
    const int16_t* p = (const int16_t*)t;
    for (int k = 0; k < 6; ++k) {
        xz[k] = p[4 + k];
    }
    for (int k = 0; k < 3; ++k) {
        memcpy(rgb + k * 3, t + kColours + k * 4, 3);
    }
    *upper = i >= n0;
    return true;
}

void lights_hover(int i) { hoveredTri = i; }

} // namespace ed
