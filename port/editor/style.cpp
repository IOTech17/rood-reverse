// The editor's look (fonts, theme), its toolbar icons and status bar.
//
// Fonts come from the system (no font file ships with the port): a UI font
// and a monospaced one for addresses and values, or ImGui's built-in font
// when none is found. VS_EDITOR_FONT / VS_EDITOR_MONO_FONT pick a file,
// VS_EDITOR_SCALE a size factor. Icons are drawn with lines and shapes, so
// they need no icon font either.
#include "editor_internal.h"

#include <SDL3/SDL.h>
#include <math.h>
#include <sys/stat.h>

namespace ed {
namespace {

ImFont* monoFont;
std::string statusHint; // set each frame by whoever owns the mouse

bool exists(const char* p)
{
    struct stat st;
    return p != nullptr && stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

const char* first_existing(const char* env, const char* const* paths)
{
    if (const char* e = SDL_getenv(env)) {
        if (exists(e)) {
            return e;
        }
    }
    for (int i = 0; paths[i] != nullptr; ++i) {
        if (exists(paths[i])) {
            return paths[i];
        }
    }
    return nullptr;
}

const char* const kUiFonts[] = {
    "/usr/share/fonts/opentype/inter/Inter-Regular.otf",
    "/usr/share/fonts/inter/Inter-Regular.otf",
    "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/google-noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/TTF/DejaVuSans.ttf",
    "/usr/share/fonts/dejavu/DejaVuSans.ttf",
    nullptr,
};
const char* const kMonoFonts[] = {
    "/usr/share/fonts/truetype/noto/NotoSansMono-Regular.ttf",
    "/usr/share/fonts/noto/NotoSansMono-Regular.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
    "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
    "/usr/share/fonts/dejavu/DejaVuSansMono.ttf",
    nullptr,
};

ImVec4 rgb(int r, int g, int b, float a = 1.0f) { return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, a); }

} // namespace

void style_init(float scale)
{
    if (const char* s = SDL_getenv("VS_EDITOR_SCALE")) {
        float f = (float)atof(s);
        if (f > 0.5f && f < 4.0f) {
            scale *= f;
        }
    }
    ImGuiIO& io = ImGui::GetIO();
    const float size = roundf(15.0f * scale);
    if (const char* ui = first_existing("VS_EDITOR_FONT", kUiFonts)) {
        io.Fonts->AddFontFromFileTTF(ui, size);
    } else {
        io.Fonts->AddFontDefault();
    }
    if (const char* mono = first_existing("VS_EDITOR_MONO_FONT", kMonoFonts)) {
        monoFont = io.Fonts->AddFontFromFileTTF(mono, size - 1.0f);
    }

    ImGuiStyle& st = ImGui::GetStyle();
    st = ImGuiStyle();
    st.WindowPadding = ImVec2(10, 8);
    st.FramePadding = ImVec2(8, 4);
    st.ItemSpacing = ImVec2(8, 6);
    st.ItemInnerSpacing = ImVec2(6, 4);
    st.IndentSpacing = 16;
    st.ScrollbarSize = 12;
    st.GrabMinSize = 10;
    st.WindowBorderSize = 1;
    st.FrameBorderSize = 0;
    st.PopupBorderSize = 1;
    st.TabBorderSize = 0;
    st.WindowRounding = 6;
    st.ChildRounding = 4;
    st.FrameRounding = 4;
    st.PopupRounding = 6;
    st.ScrollbarRounding = 6;
    st.GrabRounding = 4;
    st.TabRounding = 4;
    st.WindowTitleAlign = ImVec2(0.0f, 0.5f);
    st.SeparatorTextBorderSize = 1;
    st.SeparatorTextPadding = ImVec2(0, 4);
    st.DockingSeparatorSize = 2;

    // Dark neutral greys, one blue accent for what is active or selected.
    ImVec4* c = st.Colors;
    const ImVec4 bg = rgb(28, 29, 33), panel = rgb(34, 35, 40), raised = rgb(44, 46, 52), hover = rgb(56, 59, 66);
    const ImVec4 accent = rgb(74, 144, 226), accentDim = rgb(52, 98, 156), text = rgb(222, 224, 228);
    c[ImGuiCol_Text] = text;
    c[ImGuiCol_TextDisabled] = rgb(128, 132, 140);
    c[ImGuiCol_WindowBg] = panel;
    c[ImGuiCol_ChildBg] = rgb(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = rgb(38, 40, 45, 0.98f);
    c[ImGuiCol_Border] = rgb(18, 19, 22);
    c[ImGuiCol_BorderShadow] = rgb(0, 0, 0, 0);
    c[ImGuiCol_FrameBg] = rgb(22, 23, 26);
    c[ImGuiCol_FrameBgHovered] = rgb(30, 32, 37);
    c[ImGuiCol_FrameBgActive] = rgb(36, 38, 44);
    c[ImGuiCol_TitleBg] = bg;
    c[ImGuiCol_TitleBgActive] = bg;
    c[ImGuiCol_TitleBgCollapsed] = bg;
    c[ImGuiCol_MenuBarBg] = bg;
    c[ImGuiCol_ScrollbarBg] = rgb(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = raised;
    c[ImGuiCol_ScrollbarGrabHovered] = hover;
    c[ImGuiCol_ScrollbarGrabActive] = accentDim;
    c[ImGuiCol_CheckMark] = accent;
    c[ImGuiCol_SliderGrab] = accent;
    c[ImGuiCol_SliderGrabActive] = rgb(110, 170, 240);
    c[ImGuiCol_Button] = raised;
    c[ImGuiCol_ButtonHovered] = hover;
    c[ImGuiCol_ButtonActive] = accentDim;
    c[ImGuiCol_Header] = rgb(48, 64, 88);
    c[ImGuiCol_HeaderHovered] = rgb(52, 70, 98);
    c[ImGuiCol_HeaderActive] = accentDim;
    c[ImGuiCol_Separator] = rgb(50, 52, 58);
    c[ImGuiCol_SeparatorHovered] = accentDim;
    c[ImGuiCol_SeparatorActive] = accent;
    c[ImGuiCol_ResizeGrip] = rgb(0, 0, 0, 0);
    c[ImGuiCol_ResizeGripHovered] = accentDim;
    c[ImGuiCol_ResizeGripActive] = accent;
    c[ImGuiCol_Tab] = bg;
    c[ImGuiCol_TabHovered] = hover;
    c[ImGuiCol_TabSelected] = panel;
    c[ImGuiCol_TabSelectedOverline] = accent;
    c[ImGuiCol_TabDimmed] = bg;
    c[ImGuiCol_TabDimmedSelected] = panel;
    c[ImGuiCol_TabDimmedSelectedOverline] = rgb(80, 84, 92);
    c[ImGuiCol_DockingPreview] = rgb(74, 144, 226, 0.5f);
    c[ImGuiCol_DockingEmptyBg] = bg;
    c[ImGuiCol_TableHeaderBg] = raised;
    c[ImGuiCol_TableBorderStrong] = rgb(20, 21, 24);
    c[ImGuiCol_TableBorderLight] = rgb(44, 46, 52);
    c[ImGuiCol_TableRowBg] = rgb(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt] = rgb(255, 255, 255, 0.025f);
    c[ImGuiCol_TextSelectedBg] = rgb(74, 144, 226, 0.35f);
    c[ImGuiCol_NavCursor] = accent;
    c[ImGuiCol_ModalWindowDimBg] = rgb(0, 0, 0, 0.5f);
    st.ScaleAllSizes(scale);
}

ImFont* mono_font() { return monoFont; }

void tooltip(const char* text)
{
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", text);
    }
}

bool icon_button(const char* id, Icon icon, bool active, const char* tip, bool enabled)
{
    const float h = ImGui::GetFrameHeight();
    ImGui::BeginDisabled(!enabled);
    if (active) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
    }
    bool clicked = ImGui::Button(id, ImVec2(h * 1.25f, h));
    if (active) {
        ImGui::PopStyleColor();
    }
    ImGui::EndDisabled();
    tooltip(tip);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    ImVec2 m((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
    float r = h * 0.26f;
    ImU32 col = ImGui::GetColorU32(enabled ? ImGuiCol_Text : ImGuiCol_TextDisabled);
    float t = fmaxf(1.0f, h / 14.0f);
    switch (icon) {
    case ICON_PLAY:
        dl->AddTriangleFilled(ImVec2(m.x - r * 0.7f, m.y - r), ImVec2(m.x - r * 0.7f, m.y + r),
            ImVec2(m.x + r, m.y), col);
        break;
    case ICON_PAUSE:
        dl->AddRectFilled(ImVec2(m.x - r * 0.8f, m.y - r), ImVec2(m.x - r * 0.25f, m.y + r), col, 1);
        dl->AddRectFilled(ImVec2(m.x + r * 0.25f, m.y - r), ImVec2(m.x + r * 0.8f, m.y + r), col, 1);
        break;
    case ICON_STEP:
        dl->AddTriangleFilled(ImVec2(m.x - r, m.y - r), ImVec2(m.x - r, m.y + r), ImVec2(m.x + r * 0.4f, m.y), col);
        dl->AddRectFilled(ImVec2(m.x + r * 0.5f, m.y - r), ImVec2(m.x + r, m.y + r), col, 1);
        break;
    case ICON_WIRE:
        dl->AddTriangle(ImVec2(m.x - r, m.y + r), ImVec2(m.x + r, m.y + r), ImVec2(m.x, m.y - r), col, t);
        dl->AddLine(ImVec2(m.x, m.y - r), ImVec2(m.x, m.y + r), col, t);
        break;
    case ICON_CAMERA:
        dl->AddRect(ImVec2(m.x - r, m.y - r * 0.6f), ImVec2(m.x + r * 0.45f, m.y + r * 0.6f), col, 2, 0, t);
        dl->AddTriangleFilled(ImVec2(m.x + r * 0.45f, m.y), ImVec2(m.x + r, m.y - r * 0.55f),
            ImVec2(m.x + r, m.y + r * 0.55f), col);
        break;
    case ICON_MARKERS:
        dl->AddCircle(ImVec2(m.x, m.y - r * 0.25f), r * 0.55f, col, 12, t);
        dl->AddTriangleFilled(ImVec2(m.x - r * 0.45f, m.y + r * 0.05f), ImVec2(m.x + r * 0.45f, m.y + r * 0.05f),
            ImVec2(m.x, m.y + r), col);
        break;
    case ICON_PICK:
        dl->AddCircle(m, r * 0.8f, col, 16, t);
        dl->AddLine(ImVec2(m.x - r, m.y), ImVec2(m.x + r, m.y), col, t);
        dl->AddLine(ImVec2(m.x, m.y - r), ImVec2(m.x, m.y + r), col, t);
        break;
    case ICON_UNDO:
    case ICON_REDO: {
        float s = icon == ICON_UNDO ? 1.0f : -1.0f;
        dl->PathArcTo(m, r * 0.8f, icon == ICON_UNDO ? -2.6f : -0.55f, icon == ICON_UNDO ? 0.5f : 2.65f, 12);
        dl->PathStroke(col, 0, t);
        ImVec2 tip(m.x - s * r * 0.8f * 0.86f, m.y - r * 0.8f * 0.5f);
        dl->AddTriangleFilled(ImVec2(tip.x - s * r * 0.45f, tip.y - r * 0.1f),
            ImVec2(tip.x + s * r * 0.25f, tip.y - r * 0.45f), ImVec2(tip.x + s * r * 0.15f, tip.y + r * 0.35f), col);
        break;
    }
    }
    return clicked;
}

void status_hint(const char* text) { statusHint = text != nullptr ? text : ""; }

const std::string& status_hint_text() { return statusHint; }

void empty_state(const char* text)
{
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

} // namespace ed
