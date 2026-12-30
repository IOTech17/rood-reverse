// Pixel pick: what drew a pixel of the game picture. The software renderer
// keeps, per VRAM pixel, the address of the drawing command that wrote it
// last (pc_gpu.h pc_gpu_pick, on only while the pick is on); here the
// command is decoded from the game's packet: its kind, colour, screen
// corners, texture page, palette (CLUT) and texture box. The base for
// texture dumps and replacements: a texture is named by its page, palette
// and box.
//
// The packets are the game's own, in its RAM: exact while paused (F2);
// while running, the frame being built may already reuse them.

#include "editor_internal.h"

#include "imgui.h"

#include <stdio.h>
#include <string.h>

#include <string>

namespace ed {

namespace {

bool enabled;
uintptr_t pinned;    // the command a click kept (0 none)
uint32_t pinnedWords[16];

struct Prim {
    std::string kind;
    int corners = 0;
    int x[4] = {}, y[4] = {};
    int u[4] = {}, v[4] = {};
    bool textured = false, semi = false, raw = false, gouraud = false;
    unsigned rgb = 0;
    int clutX = -1, clutY = -1;
    int tpage = -1; // the texture page bits (polygons carry them)
    int w = 0, h = 0; // sprites
};

int sext11(uint32_t v) { return (int)((v & 0x7FF) ^ 0x400) - 0x400; }

bool decode(const uint32_t* w, Prim* p)
{
    uint32_t cmd = w[0];
    int op = (int)(cmd >> 24);
    p->rgb = cmd & 0xFFFFFF;
    p->textured = (op & 0x04) != 0;
    p->semi = (op & 0x02) != 0;
    p->raw = (op & 0x01) != 0;
    int k = 1;
    if (op >= 0x20 && op < 0x40) {
        p->gouraud = (op & 0x10) != 0;
        p->corners = (op & 0x08) ? 4 : 3;
        p->kind = std::string(p->corners == 4 ? "quad" : "triangle") + (p->gouraud ? ", shaded" : ", flat")
            + (p->textured ? ", textured" : "") + (p->semi ? ", semi-transparent" : "");
        for (int i = 0; i < p->corners; ++i) {
            if (i > 0 && p->gouraud) {
                ++k; // its colour
            }
            p->x[i] = sext11(w[k]);
            p->y[i] = sext11(w[k] >> 16);
            ++k;
            if (p->textured) {
                p->u[i] = (int)(w[k] & 0xFF);
                p->v[i] = (int)((w[k] >> 8) & 0xFF);
                if (i == 0) {
                    p->clutX = (int)((w[k] >> 16) & 0x3F) * 16;
                    p->clutY = (int)((w[k] >> 22) & 0x1FF);
                } else if (i == 1) {
                    p->tpage = (int)((w[k] >> 16) & 0x1FF);
                }
                ++k;
            }
        }
        return true;
    }
    if (op >= 0x60 && op < 0x80) {
        p->kind = std::string("sprite") + (p->textured ? ", textured" : "") + (p->semi ? ", semi-transparent" : "");
        p->x[0] = sext11(w[k]);
        p->y[0] = sext11(w[k] >> 16);
        ++k;
        if (p->textured) {
            p->u[0] = (int)(w[k] & 0xFF);
            p->v[0] = (int)((w[k] >> 8) & 0xFF);
            p->clutX = (int)((w[k] >> 16) & 0x3F) * 16;
            p->clutY = (int)((w[k] >> 22) & 0x1FF);
            ++k;
        }
        switch ((op >> 3) & 3) {
        case 0: p->w = (int)(w[k] & 0x3FF); p->h = (int)((w[k] >> 16) & 0x1FF); break;
        case 1: p->w = p->h = 1; break;
        case 2: p->w = p->h = 8; break;
        default: p->w = p->h = 16; break;
        }
        p->corners = 4;
        int xs[4] = { 0, p->w, p->w, 0 }, ys[4] = { 0, 0, p->h, p->h };
        for (int i = 0; i < 4; ++i) {
            p->x[i] = p->x[0] + xs[i];
            p->y[i] = p->y[0] + ys[i];
            p->u[i] = p->u[0] + xs[i];
            p->v[i] = p->v[0] + ys[i];
        }
        return true;
    }
    if (op >= 0x40 && op < 0x60) {
        p->kind = "line";
        p->corners = 2;
        p->x[0] = sext11(w[1]);
        p->y[0] = sext11(w[1] >> 16);
        k = (op & 0x10) ? 3 : 2;
        p->x[1] = sext11(w[k]);
        p->y[1] = sext11(w[k] >> 16);
        return true;
    }
    return false;
}

std::string describe(const PcEditorHost& host, uintptr_t at, const Prim& p)
{
    char b[512];
    int n = snprintf(b, sizeof b, "%s\ncommand at 0x%08llX\ncolour %06X", p.kind.c_str(), (unsigned long long)at,
        p.rgb);
    if (p.textured) {
        int u0 = 255, v0 = 255, u1 = 0, v1 = 0;
        for (int i = 0; i < p.corners; ++i) {
            u0 = p.u[i] < u0 ? p.u[i] : u0;
            v0 = p.v[i] < v0 ? p.v[i] : v0;
            u1 = p.u[i] > u1 ? p.u[i] : u1;
            v1 = p.v[i] > v1 ? p.v[i] : v1;
        }
        n += snprintf(b + n, sizeof b - n, "\npalette (CLUT) at VRAM %d,%d", p.clutX, p.clutY);
        if (p.tpage >= 0) {
            static const char* const depth[4] = { "4-bit", "8-bit", "15-bit", "15-bit" };
            n += snprintf(b + n, sizeof b - n, "\ntexture page at VRAM %d,%d, %s, blend %d", (p.tpage & 0xF) * 64,
                ((p.tpage >> 4) & 1) * 256, depth[(p.tpage >> 7) & 3], (p.tpage >> 5) & 3);
        } else {
            n += snprintf(b + n, sizeof b - n, "\ntexture page: the current draw mode");
        }
        n += snprintf(b + n, sizeof b - n, "\ntexture box u %d..%d, v %d..%d", u0, u1, v0, v1);
        char name[80];
        if (p.tpage >= 0 && host.texture_name != nullptr
            && host.texture_name((p.tpage & 0xF) * 64, ((p.tpage >> 4) & 1) * 256, ((p.tpage >> 7) & 3) == 3 ? 2 : (p.tpage >> 7) & 3,
                p.clutX, p.clutY, u0, v0, u1, v1, name, (int)sizeof name)) {
            n += snprintf(b + n, sizeof b - n, "\ntexture pack name %s.png", name);
        }
    }
    return b;
}

// The command's words if they are readable (a copy: the game may reuse them).
bool fetch(uintptr_t at, uint32_t out[16])
{
    if (at < 16 || (at & 3) != 0 || !readable(at, 16 * 4)) {
        return false;
    }
    memcpy(out, (const void*)at, 16 * 4);
    return true;
}

void outline(ImDrawList* dl, ImVec2 origin, float kx, float ky, const Prim& p, ImU32 col)
{
    ImVec2 v[4];
    for (int i = 0; i < p.corners; ++i) {
        v[i] = ImVec2(origin.x + p.x[i] * kx, origin.y + p.y[i] * ky);
    }
    if (p.corners == 2) {
        dl->AddLine(v[0], v[1], col, 2.0f);
    } else if (p.corners == 3) {
        dl->AddTriangle(v[0], v[1], v[2], col, 2.0f);
    } else if (p.kind.rfind("sprite", 0) == 0) {
        dl->AddQuad(v[0], v[1], v[2], v[3], col, 2.0f);
    } else { // a polygon quad: corners 0 1 3 2 around
        dl->AddQuad(v[0], v[1], v[3], v[2], col, 2.0f);
    }
}

} // namespace

bool pick_enabled() { return enabled; }

void pick_toggle(const PcEditorHost& host)
{
    if (host.pick_enable == nullptr) {
        return;
    }
    if (ImGui::Checkbox("Pixel pick", &enabled)) {
        host.pick_enable(enabled ? 1 : 0);
        pinned = 0;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Point at the game picture: what drew that pixel.\nClick to keep it here. Exact while paused.");
    }
    if (enabled && pinned != 0) {
        Prim p;
        if (decode(pinnedWords, &p)) {
            ImGui::TextUnformatted(describe(host, pinned, p).c_str());
        }
    }
}

// Over the game picture (origin, size; the picture is gameW x gameH);
// false when it did nothing (the markers then take the pointer).
bool pick_draw(const PcEditorHost& host, ImVec2 origin, ImVec2 size, int gameW, int gameH)
{
    if (!enabled || host.pick_at == nullptr || gameW <= 0 || gameH <= 0) {
        return false;
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float kx = size.x / gameW, ky = size.y / gameH;
    dl->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y), true);
    Prim p;
    if (pinned != 0 && decode(pinnedWords, &p)) {
        outline(dl, origin, kx, ky, p, IM_COL32(255, 80, 80, 255));
    }
    ImVec2 m = ImGui::GetMousePos();
    int px = (int)((m.x - origin.x) / kx), py = (int)((m.y - origin.y) / ky);
    bool over = ImGui::IsWindowHovered() && px >= 0 && py >= 0 && px < gameW && py < gameH;
    if (over) {
        uintptr_t at = host.pick_at(px, py);
        uint32_t words[16];
        if (at == 0) {
            ImGui::SetTooltip("pixel %d,%d: nothing recorded yet (wait a frame)", px, py);
        } else if (at == 1) {
            ImGui::SetTooltip("pixel %d,%d: the screen clear (a fill)", px, py);
        } else if (at == 2) {
            ImGui::SetTooltip("pixel %d,%d: an image upload or copy (a movie, a picture)", px, py);
        } else if (fetch(at, words) && decode(words, &p)) {
            outline(dl, origin, kx, ky, p, IM_COL32(255, 255, 255, 255));
            ImGui::SetTooltip("pixel %d,%d\n%s", px, py, describe(host, at, p).c_str());
            if (ImGui::IsMouseClicked(0)) {
                pinned = at;
                memcpy(pinnedWords, words, sizeof words);
            }
        } else {
            ImGui::SetTooltip("pixel %d,%d: command at 0x%08llX (gone or unknown)", px, py, (unsigned long long)at);
        }
    }
    dl->PopClipRect();
    return over;
}

// QA: the description of what drew pixel (x, y); pin: keep it as a click does.
std::string pick_describe(const PcEditorHost& host, int x, int y, bool pin)
{
    uintptr_t at = host.pick_at ? host.pick_at(x, y) : 0;
    uint32_t words[16];
    Prim p;
    if (at > 2 && fetch(at, words) && decode(words, &p)) {
        if (pin) {
            pinned = at;
            memcpy(pinnedWords, words, sizeof words);
        }
        return describe(host, at, p);
    }
    return "code " + std::to_string((unsigned long long)at);
}

void pick_set_enabled(const PcEditorHost& host, bool on)
{
    enabled = on;
    if (host.pick_enable) {
        host.pick_enable(on ? 1 : 0);
    }
}

} // namespace ed
