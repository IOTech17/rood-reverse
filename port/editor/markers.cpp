// Markers over the Game panel: the game's objects (Ashley and the other
// actors, crates and cubes, chests, doors) projected with the game's own
// camera, clickable. A click opens the object's data in the Inspector (by
// path, so the selection is the same thing a saved edit or a mod names),
// and a chest also in the Room window.
//
// Projection: vs_scratch.viewMatrix (scratchpad 0x1F800014, world to view,
// set by vs_battle_updateViewMatrix with the X aspect and the far clip
// scale) then the GTE's perspective: SX = OFX + H * x / z, SY = OFY + H * y / z
// (control registers 24, 25, 26).
//
// Read-only on the game; works on the software renderer. The OpenGL
// renderer will add picking of the drawn geometry itself.

#include "editor_internal.h"

#include "imgui.h"

#include <SDL3/SDL.h>

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

namespace ed {

namespace {

enum MarkerKind { MK_ACTOR = SK_ACTOR, MK_OBJECT = SK_OBJECT, MK_CHEST = SK_CHEST, MK_DOOR = SK_DOOR, MK_LIGHT,
    MK_COUNT };
using Marker = SceneObject;

// A drag in progress: the actor's model record and its values before.
struct Drag {
    std::string move;
    long before[8]; // position x y z, lastPosition x y z, tile x z
    bool active = false;
} drag;
const char* const kMoveFields[8] = { ".position.vx", ".position.vy", ".position.vz", ".lastPosition.vx",
    ".lastPosition.vy", ".lastPosition.vz", ".currentTile.x", ".currentTile.z" };

// Move handles on the selected actor: an arrow along world X and one along
// Z; dragging one moves the actor along it (Ctrl: snapped to tile centres).
struct Axis {
    int axis = -1; // 0 x, 1 z: the handle being dragged
    std::string entity;
    int x0, z0;    // the position when the drag started
    ImVec2 mouse0; // the pointer then
    ImVec2 dir;    // the handle on the screen: pixels per kHandle world units
} axisDrag;
const int kHandle = 256;

bool show[MK_COUNT] = { true, true, true, true, SDL_getenv("VS_EDITOR_LIGHT") != nullptr };
const char* const kindNames[MK_COUNT] = { "Actors", "Objects", "Chests", "Doors", "Light" };
const ImU32 kindColours[MK_COUNT] = { IM_COL32(90, 200, 255, 255), IM_COL32(255, 200, 80, 255),
    IM_COL32(120, 255, 120, 255), IM_COL32(230, 120, 255, 255), IM_COL32(255, 255, 160, 255) };
std::string selectedPath;

const uintptr_t kViewMatrix = 0x1F800014; // vs_Scratch.viewMatrix (src/include/scratch.h)

bool num(const std::string& path, long* v)
{
    Location loc;
    uint64_t raw;
    if (!resolve_path(path, &loc) || !read_raw(loc, &raw)) {
        return false;
    }
    // Sign-extend by size: positions and heights are signed.
    int bits = loc.bitSize ? loc.bitSize : (int)loc.size * 8;
    if (bits > 0 && bits < 64 && (raw >> (bits - 1)) & 1) {
        raw |= ~0ull << bits;
    }
    *v = (long)(int64_t)raw;
    return true;
}

bool vec(const std::string& path, int* x, int* y, int* z)
{
    long a, b, c;
    if (!num(path + ".vx", &a) || !num(path + ".vy", &b) || !num(path + ".vz", &c)) {
        return false;
    }
    *x = (int)a;
    *y = (int)b;
    *z = (int)c;
    return true;
}

// The floor height at a tile's centre (bot_state.c tile_height, 2EA3C.c
// func_80099514): world units, negative is up; fallback when off the map.
int tile_height(int tx, int tz, int fallback)
{
    const std::string map = "vs_battle_roomData.collisionMapSection*";
    Location m;
    long w, h, unk4, unk6;
    if (!resolve_path(map, &m) || !num(map + ".width", &w) || !num(map + ".height", &h) || !num(map + ".unk4", &unk4)
        || !num(map + ".unk6", &unk6) || tx < 0 || tz < 0 || tx >= w || tz >= h) {
        return fallback;
    }
    uintptr_t cells = m.addr + m.size;
    uintptr_t blocks = cells + (uintptr_t)unk6 * 4;
    uintptr_t cellAt = cells + (uintptr_t)(tz * w + tx) * 2;
    if (!readable(cellAt, 2)) {
        return fallback;
    }
    uint16_t cell;
    memcpy(&cell, (const void*)cellAt, 2);
    uintptr_t subAt = blocks + (uintptr_t)(cell & 0x7FF) * 16 + 2 * 4 + 2;
    if (!readable(subAt, 1)) {
        return fallback;
    }
    int sub = *(const signed char*)subAt;
    int y = ((int)unk4 - ((sub + ((cell & 0xF800) >> 9)) & 0x7F) * 2) * 8;
    return y > 0 ? fallback : y;
}

std::string actor_name(int i)
{
    char p[64];
    snprintf(p, sizeof p, "vs_battle_actors[%d]*.stats*.name", i);
    Location loc;
    if (!resolve_path(p, &loc) || loc.size == 0 || loc.size > 64) {
        return "";
    }
    // Actors in some scenes hold no name there: garbage is not a name.
    std::string n = game_text((const unsigned char*)loc.addr, loc.size);
    bool letter = false;
    for (char c : n) {
        if (c == '?') {
            return "";
        }
        letter = letter || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    }
    return letter ? n : "";
}

} // namespace

void scene_collect(std::vector<SceneObject>& out)
{
    char p[96];
    int ax = 0, ay = 0, az = 0;
    bool ashley = vec("D_800F4538[0]*.unk0.position", &ax, &ay, &az);
    for (int i = 0; i < 16; ++i) {
        Marker m;
        snprintf(p, sizeof p, "D_800F4538[%d]*.unk0.position", i);
        if (vec(p, &m.x, &m.y, &m.z)) {
            m.kind = MK_ACTOR;
            std::string n = actor_name(i);
            m.label = i == 0 ? "Ashley" : (n.empty() ? "Actor " + std::to_string(i) : n);
            snprintf(p, sizeof p, "vs_battle_actors[%d]*", i);
            m.path = p;
            snprintf(p, sizeof p, "D_800F4538[%d]*.unk0", i);
            m.entity = p;
            out.push_back(m);
            continue;
        }
        snprintf(p, sizeof p, "D_800F45E0[%d]*.unk0.position", i);
        if (vec(p, &m.x, &m.y, &m.z)) {
            m.kind = MK_OBJECT;
            m.label = "Object " + std::to_string(i);
            snprintf(p, sizeof p, "D_800F45E0[%d]*", i);
            m.path = p;
            out.push_back(m);
        }
    }
    int floor = ashley ? ay : 0;
    long n = 0, size = 0;
    Location c0;
    if (num("vs_battle_roomData.header.section13Len", &n) && resolve_path("vs_battle_roomData.section13[0]", &c0)
        && c0.size > 0) {
        size = c0.size;
        for (long k = 0; k < n / size && k < 64; ++k) {
            long tx, tz;
            snprintf(p, sizeof p, "vs_battle_roomData.section13[%ld]", k);
            if (num(std::string(p) + ".unk0", &tx) && num(std::string(p) + ".unk2", &tz)) {
                Marker m { MK_CHEST, "Chest " + std::to_string(k), p, (int)tx * 128 + 64, 0, (int)tz * 128 + 64 };
                m.y = tile_height((int)tx, (int)tz, floor);
                out.push_back(m);
            }
        }
    }
    if (num("vs_battle_roomData.header.doorSectionLen", &n)) {
        for (long k = 0; k < n / 12 && k < 64; ++k) {
            long tx, tz, zone, room;
            snprintf(p, sizeof p, "vs_battle_roomData.doorSection[%ld]", k);
            std::string d = p;
            if (num(d + ".triggerTile.x", &tx) && num(d + ".triggerTile.z", &tz) && num(d + ".zndId", &zone)
                && num(d + ".mpdId", &room)) {
                Marker m { MK_DOOR, "Door to " + std::to_string(zone) + "/" + std::to_string(room), d,
                    (int)tx * 128 + 64, 0, (int)tz * 128 + 64 };
                m.y = tile_height((int)tx, (int)tz, floor);
                out.push_back(m);
            }
        }
    }
}

const char* const kSceneKindNames[SK_KINDS] = { "Actors", "Objects", "Chests", "Doors" };
const ImU32 kSceneKindColours[SK_KINDS] = { IM_COL32(90, 200, 255, 255), IM_COL32(255, 200, 80, 255),
    IM_COL32(120, 255, 120, 255), IM_COL32(230, 120, 255, 255) };
const std::string& scene_selected() { return selectedPath; }
void scene_select(const std::string& path) { selectedPath = path; }
bool read_num(const std::string& path, long* v) { return num(path, v); }

namespace {

// World to game-picture pixels; false when behind the camera.
// The game's horizontal squeeze for a wide picture (pc_editor.h aspectW/H).
double squeeze(const PcEditorHost& host)
{
    return host.aspectW > 0 && host.aspectH > 0 ? 4.0 * host.aspectH / (3.0 * host.aspectW) : 1.0;
}

// The view of the shown picture: the game's, or the paused live view's.
bool view(const PcEditorHost& host, int16_t m[9], int32_t t[3], uint32_t ctrl[3])
{
    if (preview_view(m, t, ctrl)) {
        return true;
    }
    if (host.gte_ctrl == nullptr || !readable(kViewMatrix, 32)) {
        return false;
    }
    memcpy(m, (const void*)kViewMatrix, 9 * sizeof m[0]);
    memcpy(t, (const void*)(kViewMatrix + 20), 3 * sizeof t[0]);
    memcpy(ctrl, &host.gte_ctrl[24], 3 * sizeof ctrl[0]);
    return true;
}

bool project(const PcEditorHost& host, int x, int y, int z, float* sx, float* sy)
{
    int16_t m[9];
    int32_t t[3];
    uint32_t ctrl[3];
    if (!view(host, m, t, ctrl)) {
        return false;
    }
    double v[3];
    for (int r = 0; r < 3; ++r) {
        v[r] = ((double)m[r * 3] * x + (double)m[r * 3 + 1] * y + (double)m[r * 3 + 2] * z) / 4096.0 + t[r];
    }
    if (v[2] < 16) {
        return false;
    }
    double ofx = (int32_t)ctrl[0] / 65536.0, ofy = (int32_t)ctrl[1] / 65536.0;
    double h = (double)(uint16_t)ctrl[2];
    *sx = (float)(ofx + h * squeeze(host) * v[0] / v[2]);
    *sy = (float)(ofy + h * v[1] / v[2]);
    return true;
}

// Game-picture pixel to the world point on the horizontal plane at height
// y (the inverse of project); false when the ray misses it.
bool unproject(const PcEditorHost& host, float sx, float sy, int y, int* wx, int* wz)
{
    int16_t m[9];
    int32_t t[3];
    uint32_t ctrl[3];
    if (!view(host, m, t, ctrl)) {
        return false;
    }
    double a[9], inv[9];
    for (int i = 0; i < 9; ++i) {
        a[i] = m[i] / 4096.0;
    }
    double det = a[0] * (a[4] * a[8] - a[5] * a[7]) - a[1] * (a[3] * a[8] - a[5] * a[6])
        + a[2] * (a[3] * a[7] - a[4] * a[6]);
    if (det == 0) {
        return false;
    }
    inv[0] = (a[4] * a[8] - a[5] * a[7]) / det;
    inv[1] = (a[2] * a[7] - a[1] * a[8]) / det;
    inv[2] = (a[1] * a[5] - a[2] * a[4]) / det;
    inv[3] = (a[5] * a[6] - a[3] * a[8]) / det;
    inv[4] = (a[0] * a[8] - a[2] * a[6]) / det;
    inv[5] = (a[2] * a[3] - a[0] * a[5]) / det;
    inv[6] = (a[3] * a[7] - a[4] * a[6]) / det;
    inv[7] = (a[1] * a[6] - a[0] * a[7]) / det;
    inv[8] = (a[0] * a[4] - a[1] * a[3]) / det;
    double h = (double)(uint16_t)ctrl[2];
    double d[3] = { (sx - (int32_t)ctrl[0] / 65536.0) / (h * squeeze(host)),
        (sy - (int32_t)ctrl[1] / 65536.0) / h, 1 };
    double id[3], it[3];
    for (int r = 0; r < 3; ++r) {
        id[r] = inv[r * 3] * d[0] + inv[r * 3 + 1] * d[1] + inv[r * 3 + 2] * d[2];
        it[r] = inv[r * 3] * t[0] + inv[r * 3 + 1] * t[1] + inv[r * 3 + 2] * t[2];
    }
    if (id[1] == 0) {
        return false;
    }
    double vz = (y + it[1]) / id[1]; // P = vz * id - it, with P.y = y
    if (vz <= 16) {
        return false;
    }
    *wx = (int)(vz * id[0] - it[0]);
    *wz = (int)(vz * id[2] - it[2]);
    return true;
}

void write_move(const std::string& move, const long v[8])
{
    for (int f = 0; f < 8; ++f) {
        Location loc;
        if (resolve_path(move + kMoveFields[f], &loc)) {
            write_raw(loc, (uint64_t)v[f]);
        }
    }
}

void drag_begin(const std::string& move)
{
    drag.move = move;
    bool ok = true;
    for (int f = 0; f < 8; ++f) {
        ok = ok && num(move + kMoveFields[f], &drag.before[f]);
    }
    drag.active = ok;
}

// The dragged actor at a game-picture point, on the floor there.
void drag_to(const PcEditorHost& host, float sx, float sy)
{
    int wx, wz;
    if (unproject(host, sx, sy, (int)drag.before[1], &wx, &wz)) {
        int tx = wx >> 7, tz = wz >> 7;
        int y = tile_height(tx, tz, (int)drag.before[1]);
        long now[8] = { wx, y, wz, wx, y, wz, tx, tz };
        write_move(drag.move, now);
    }
}

void drag_end()
{
    long after[8];
    for (int f = 0; f < 8; ++f) {
        after[f] = drag.before[f];
        num(drag.move + kMoveFields[f], &after[f]);
    }
    write_move(drag.move, drag.before); // so each edit records the true value before
    edit_group_begin();
    for (int f = 0; f < 8; ++f) {
        edit_set(drag.move + kMoveFields[f], (uint64_t)after[f]);
    }
    edit_group_end();
    drag.active = false;
}

float edge(ImVec2 a, ImVec2 b, ImVec2 p) { return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x); }

// The light's floor triangles, in their colours, half transparent, on the
// floor under them; the one under the pointer is outlined and named.
void draw_light(const PcEditorHost& host, ImDrawList* dl, ImVec2 origin, ImVec2 size, float kx, float ky,
    const ImVec2* mouse)
{
    int n = lights_count(), hovered = -1;
    long ay = 0;
    num("D_800F4538[0]*.unk0.position.vy", &ay);
    dl->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y), true);
    ImVec2 hv[3];
    for (int i = 0; i < n; ++i) {
        int xz[6];
        unsigned char c[9];
        bool upper;
        if (!lights_triangle(i, xz, c, &upper)) {
            break;
        }
        ImVec2 v[3];
        bool ok = true;
        for (int k = 0; k < 3 && ok; ++k) {
            // A corner sits on tile edges: take the height just inside.
            int x = xz[k * 2], z = xz[k * 2 + 1];
            int y = tile_height((x - 1) >> 7, (z - 1) >> 7, (int)ay);
            float sx, sy;
            ok = project(host, x, y, z, &sx, &sy);
            v[k] = ImVec2(origin.x + sx * kx, origin.y + sy * ky);
        }
        if (!ok) {
            continue;
        }
        ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
        dl->PrimReserve(3, 3);
        ImDrawIdx first = (ImDrawIdx)dl->_VtxCurrentIdx;
        for (int k = 0; k < 3; ++k) {
            dl->PrimWriteIdx((ImDrawIdx)(first + k));
        }
        for (int k = 0; k < 3; ++k) {
            dl->PrimWriteVtx(v[k], uv, IM_COL32(c[k * 3], c[k * 3 + 1], c[k * 3 + 2], 170));
        }
        dl->AddTriangle(v[0], v[1], v[2], IM_COL32(255, 255, 255, 50), 1.0f);
        if (mouse != nullptr) {
            float e0 = edge(v[0], v[1], *mouse), e1 = edge(v[1], v[2], *mouse), e2 = edge(v[2], v[0], *mouse);
            if ((e0 >= 0 && e1 >= 0 && e2 >= 0) || (e0 <= 0 && e1 <= 0 && e2 <= 0)) {
                hovered = i;
                memcpy(hv, v, sizeof hv);
            }
        }
    }
    if (hovered >= 0) {
        dl->AddTriangle(hv[0], hv[1], hv[2], IM_COL32(255, 255, 160, 255), 2.0f);
        ImGui::SetTooltip("Light triangle %d\n(its colours: Room window, Light)", hovered);
    }
    lights_hover(hovered);
    dl->PopClipRect();
}

} // namespace

int floor_height(int tx, int tz, int fallback) { return tile_height(tx, tz, fallback); }

bool scene_project(const PcEditorHost& host, int x, int y, int z, float* sx, float* sy)
{
    return project(host, x, y, z, sx, sy);
}

bool scene_floor_at(const PcEditorHost& host, float sx, float sy, int yHint, int out[3])
{
    // The ray meets the plane at the floor's height: a few rounds, as the
    // floor under the first guess gives the height for the next one.
    int y = yHint, wx = 0, wz = 0;
    for (int round = 0; round < 4; ++round) {
        if (!unproject(host, sx, sy, y, &wx, &wz)) {
            return false;
        }
        int floor = tile_height(wx >> 7, wz >> 7, y);
        if (floor == y) {
            break;
        }
        y = floor;
    }
    out[0] = wx;
    out[1] = y;
    out[2] = wz;
    return true;
}

bool markers_test_move(const PcEditorHost& host, int actor, float sx, float sy)
{
    char p[48];
    snprintf(p, sizeof p, "D_800F4538[%d]*.unk0", actor);
    drag_begin(p);
    if (!drag.active) {
        return false;
    }
    drag_to(host, sx, sy);
    drag_end();
    return true;
}

bool markers_shown() { return show[0] || show[1] || show[2] || show[3]; }

void markers_show(bool v)
{
    for (int k = 0; k < 4; ++k) { // the light has its own switch
        show[k] = v;
    }
}

void markers_toggles()
{
    ImGuiStyle& style = ImGui::GetStyle();
    for (int k = 0; k < MK_COUNT; ++k) {
        // Wrap to the next line when the window is narrow.
        float w = ImGui::GetFrameHeight() + style.ItemInnerSpacing.x + ImGui::CalcTextSize(kindNames[k]).x;
        float right = ImGui::GetItemRectMax().x + style.ItemSpacing.x + w;
        if (k > 0 && right <= ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x) {
            ImGui::SameLine();
        }
        ImGui::PushStyleColor(ImGuiCol_CheckMark, kindColours[k]);
        ImGui::Checkbox(kindNames[k], &show[k]);
        ImGui::PopStyleColor();
    }
}

void markers_draw(const PcEditorHost& host, ImVec2 origin, ImVec2 size, int gameW, int gameH)
{
    if (gameW <= 0 || gameH <= 0) {
        return;
    }
    std::vector<Marker> ms;
    scene_collect(ms);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float kx = size.x / gameW, ky = size.y / gameH;
    ImVec2 mouse = ImGui::GetMousePos();
    bool hoveredPanel = ImGui::IsWindowHovered();
    if (show[MK_LIGHT] && !drag.active) {
        draw_light(host, dl, origin, size, kx, ky, hoveredPanel ? &mouse : nullptr);
    }
    int best = -1;
    float bestD = 12.0f * 12.0f;
    std::vector<ImVec2> at(ms.size());
    std::vector<bool> visible(ms.size(), false);
    dl->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y), true);
    for (size_t i = 0; i < ms.size(); ++i) {
        const Marker& m = ms[i];
        float sx, sy;
        if (!show[m.kind] || !project(host, m.x, m.y, m.z, &sx, &sy)) {
            continue;
        }
        at[i] = ImVec2(origin.x + sx * kx, origin.y + sy * ky);
        visible[i] = true;
        float dx = at[i].x - mouse.x, dy = at[i].y - mouse.y;
        if (hoveredPanel && dx * dx + dy * dy < bestD) {
            bestD = dx * dx + dy * dy;
            best = (int)i;
        }
    }
    for (size_t i = 0; i < ms.size(); ++i) {
        if (!visible[i]) {
            continue;
        }
        const Marker& m = ms[i];
        bool sel = m.path == selectedPath, hov = (int)i == best;
        ImU32 col = kindColours[m.kind];
        float r = sel || hov ? 7.0f : 5.0f;
        dl->AddCircleFilled(at[i], r, IM_COL32(0, 0, 0, 160));
        dl->AddCircle(at[i], r, col, 0, sel ? 3.0f : 2.0f);
        static const bool allLabels = SDL_getenv("VS_EDITOR_LABELS") != nullptr; // QA
        if (sel || hov || allLabels) {
            ImVec2 ts = ImGui::CalcTextSize(m.label.c_str());
            ImVec2 p(at[i].x - ts.x / 2, at[i].y - r - ts.y - 3);
            dl->AddRectFilled(ImVec2(p.x - 3, p.y - 1), ImVec2(p.x + ts.x + 3, p.y + ts.y + 1), IM_COL32(0, 0, 0, 190), 3);
            dl->AddText(p, col, m.label.c_str());
        }
    }
    // The selected actor's handles.
    int hoverAxis = -1;
    for (size_t i = 0; i < ms.size(); ++i) {
        const Marker& m = ms[i];
        if (!visible[i] || m.path != selectedPath || m.kind != MK_ACTOR || drag.active) {
            continue;
        }
        static const ImU32 axisColours[2] = { IM_COL32(255, 80, 80, 255), IM_COL32(80, 140, 255, 255) };
        for (int a = 0; a < 2; ++a) {
            float ex, ey;
            if (!project(host, m.x + (a == 0 ? kHandle : 0), m.y, m.z + (a == 1 ? kHandle : 0), &ex, &ey)) {
                continue;
            }
            ImVec2 end(origin.x + ex * kx, origin.y + ey * ky);
            ImVec2 d(end.x - at[i].x, end.y - at[i].y);
            float len2 = d.x * d.x + d.y * d.y;
            if (len2 < 1.0f) {
                continue;
            }
            // the pointer's distance to the handle
            float t = ((mouse.x - at[i].x) * d.x + (mouse.y - at[i].y) * d.y) / len2;
            t = t < 0 ? 0 : t > 1 ? 1 : t;
            float px = at[i].x + d.x * t - mouse.x, py = at[i].y + d.y * t - mouse.y;
            bool hot = axisDrag.axis == a || (axisDrag.axis < 0 && hoveredPanel && px * px + py * py < 36.0f && t > 0.15f);
            if (hot && axisDrag.axis < 0) {
                hoverAxis = a;
            }
            dl->AddLine(at[i], end, axisColours[a], hot ? 4.0f : 2.5f);
            float l = sqrtf(len2);
            ImVec2 u(d.x / l, d.y / l), n(-u.y, u.x);
            dl->AddTriangleFilled(ImVec2(end.x + u.x * 10, end.y + u.y * 10), ImVec2(end.x + n.x * 5, end.y + n.y * 5),
                ImVec2(end.x - n.x * 5, end.y - n.y * 5), axisColours[a]);
            if (hot && axisDrag.axis < 0 && ImGui::IsMouseClicked(0)) {
                axisDrag.axis = a;
                axisDrag.entity = m.entity;
                axisDrag.x0 = m.x;
                axisDrag.z0 = m.z;
                axisDrag.mouse0 = mouse;
                axisDrag.dir = d;
                edit_group_begin();
            }
        }
    }
    dl->PopClipRect();
    if (axisDrag.axis >= 0) {
        ImVec2 d = axisDrag.dir;
        float moved = ((mouse.x - axisDrag.mouse0.x) * d.x + (mouse.y - axisDrag.mouse0.y) * d.y)
            / (d.x * d.x + d.y * d.y) * kHandle;
        int x = axisDrag.x0, z = axisDrag.z0;
        int& v = axisDrag.axis == 0 ? x : z;
        v += (int)lrintf(moved);
        if (ImGui::GetIO().KeyCtrl) {
            v = (v & ~127) + 64; // the tile's centre
        }
        scene_move(axisDrag.entity, x, z);
        ImGui::SetTooltip("%s %d%s", axisDrag.axis == 0 ? "x" : "z", v, ImGui::GetIO().KeyCtrl ? " (tile centre)" : "");
        if (!ImGui::IsMouseDown(0)) {
            edit_group_end();
            axisDrag.axis = -1;
        }
        return;
    }
    if (hoverAxis >= 0) {
        ImGui::SetTooltip("drag: move along %s (Ctrl: snap to tile centres)", hoverAxis == 0 ? "x" : "z");
        return;
    }
    // Dragging an actor: it follows the pointer on the floor (its height
    // from the tile it is over); on release the move becomes one edit group
    // (undo, saved with the room).
    if (drag.active) {
        drag_to(host, (mouse.x - origin.x) / kx, (mouse.y - origin.y) / ky);
        if (!ImGui::IsMouseDown(0)) {
            drag_end();
        }
        return;
    }
    if (best >= 0) {
        ImGui::SetTooltip("%s\n%s\nworld %d, %d, %d\nclick: open in the Inspector%s", ms[best].label.c_str(),
            ms[best].path.c_str(), ms[best].x, ms[best].y, ms[best].z,
            ms[best].kind != MK_ACTOR ? "" : "\ndrag: move it (pause first: F2)");
        if (ImGui::IsMouseClicked(0) && ms[best].kind == MK_ACTOR) {
            drag_begin(ms[best].entity);
        }
        if (ImGui::IsMouseClicked(0)) {
            selectedPath = ms[best].path;
            inspector_open(selectedPath.c_str());
            if (ms[best].kind == MK_CHEST) {
                room_focus();
            }
        }
    }
}

void markers_select(const char* path) { selectedPath = path; }

bool scene_move(const std::string& entity, int x, int z)
{
    long before[8];
    for (int f = 0; f < 8; ++f) {
        if (!num(entity + kMoveFields[f], &before[f])) {
            return false;
        }
    }
    int tx = x >> 7, tz = z >> 7;
    int y = tile_height(tx, tz, (int)before[1]);
    long now[8] = { x, y, z, x, y, z, tx, tz };
    edit_group_begin();
    for (int f = 0; f < 8; ++f) {
        edit_set(entity + kMoveFields[f], (uint64_t)now[f]);
    }
    edit_group_end();
    return true;
}

} // namespace ed
