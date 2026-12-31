// In-game editor shell (F1): see port/include/psxsys/pc_editor.h.
//
// Slice 1: Dear ImGui on the SDL3 renderer, docking, the game picture as a
// panel (4:3), Pause / Step at frame boundaries, and a VRAM viewer. The
// inspectors, edits (commands with undo, saved as data layers) and the
// tools built on them come next; this file is only the shell they dock in.
//
// Host code, pointer-size clean: nothing here assumes 32-bit or a PS1
// address, so it moves to the 64-bit build unchanged.

#include "pc_editor.h"
#include "editor_internal.h"

#include "imgui.h"
#include "imgui_internal.h" // DockBuilder (default layout)
#include "backends/imgui_impl_sdl3.h"
#include "backends/imgui_impl_opengl3.h"
#include "backends/imgui_impl_sdlrenderer3.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

namespace {

SDL_Window* window;
SDL_Renderer* renderer;
PcEditorHost host;
bool ready;
bool open;
bool paused;
bool stepPending;
bool liveView = true;  // View > Live view while paused
bool viewDirty;        // a value changed since the last preview
bool viewShown;        // the picture is a preview: seen with the view below
int16_t viewM[9];
int32_t viewT[3];
uint32_t viewCtrl[3];
std::string iniPath;

// Windows (View menu).
bool showGame = true;
bool showFrame = true;
bool showVram = true;
bool showGlobals = true;
bool showInspector = true;
bool resetLayout;
bool showEdits = true;
bool showRoom = true;
bool showBuilder = true;
bool showScripts = true;
bool showOutliner = true;
bool showDetails = true;
bool showHelp;     // Help > Quick start
int focusDefaults; // frames until the default tabs are brought forward
// VS_EDITOR_TEST_EDITS="FRAME:path=value;undo;..." (QA): applied at that frame.
std::string testEdits;
long testEditsFrame = -1;
int testEditsWait;

// VRAM viewer.
SDL_Texture* vramTex;
uintptr_t vramGl; // the VRAM texture in an OpenGL window
int vramGlSize;
std::vector<uint32_t> vramRgba;
float vramZoom = 1.0f;
bool vramOpaque = true; // ignore the mask bit (STP) when drawing
bool wireframe = SDL_getenv("VS_EDITOR_WIRE") != nullptr; // QA: on from the start

const char* const kGame = "Game";
const char* const kFrame = "Display";
const char* const kVram = "VRAM";

// PS1 15-bit pixel (R bits 0-4, G 5-9, B 10-14, STP 15) to SDL RGBA8888.
inline uint32_t ps1_to_rgba(uint16_t p, bool opaque)
{
    uint32_t r = (p & 31u) << 3, g = ((p >> 5) & 31u) << 3, b = ((p >> 10) & 31u) << 3;
    r |= r >> 5;
    g |= g >> 5;
    b |= b >> 5;
    uint32_t a = (opaque || p != 0) ? 255u : 0u; // 0x0000 is the transparent texel
    return (r << 24) | (g << 16) | (b << 8) | a;
}

void default_layout(ImGuiID dock)
{
    ImGui::DockBuilderRemoveNode(dock);
    ImGui::DockBuilderAddNode(dock, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dock, ImGui::GetMainViewport()->WorkSize);
    ImGuiID right, left, centre = dock;
    left = ImGui::DockBuilderSplitNode(centre, ImGuiDir_Left, 0.18f, nullptr, &centre);
    right = ImGui::DockBuilderSplitNode(centre, ImGuiDir_Right, 0.45f, nullptr, &centre);
    ImGuiID rightBottom;
    ImGuiID rightTop = ImGui::DockBuilderSplitNode(right, ImGuiDir_Up, 0.36f, nullptr, &rightBottom);
    ImGuiID bottom = ImGui::DockBuilderSplitNode(centre, ImGuiDir_Down, 0.42f, nullptr, &centre);
    ImGui::DockBuilderDockWindow(kGame, centre);
    ImGui::DockBuilderDockWindow(ed::kScripts, bottom);
    // Tabs in this order; the everyday ones (Outliner, Display, Details) are
    // brought forward once the windows exist (focusDefaults).
    ImGui::DockBuilderDockWindow(ed::kOutliner, left);

    // Top: view options, edits and the developer windows (memory); bottom:
    // the everyday room windows, few enough for their tabs to fit.
    ImGui::DockBuilderDockWindow(kFrame, rightTop);
    ImGui::DockBuilderDockWindow(ed::kEdits, rightTop);
    ImGui::DockBuilderDockWindow(ed::kInspector, rightTop);
    ImGui::DockBuilderDockWindow(ed::kGlobals, rightTop);
    ImGui::DockBuilderDockWindow(kVram, rightTop);
    ImGui::DockBuilderDockWindow(ed::kDetails, rightBottom);
    ImGui::DockBuilderDockWindow(ed::kBuilder, rightBottom);
    ImGui::DockBuilderDockWindow(ed::kRoom, rightBottom);
    ImGui::DockBuilderFinish(dock);
    focusDefaults = 8; // the windows must exist and be docked first
}

bool askSettings; // the Game menu's Settings: asks before it restarts the game

void settings_dialog()
{
    static std::string failed;
    static const char* const kTitle = "Open the settings?";
    static const char* test = SDL_getenv("VS_EDITOR_TEST_SETTINGS"); // QA: "ask" shows it, "go" restarts at once
    if (test != nullptr && strcmp(test, "go") == 0) {
        SDL_unsetenv_unsafe("VS_EDITOR_TEST_SETTINGS");
        ed::restart_game(false, { "--setup" });
    }
    askSettings |= test != nullptr && !ImGui::IsPopupOpen(kTitle);
    if (askSettings) {
        askSettings = false;
        failed.clear();
        ImGui::OpenPopup(kTitle);
    }
    if (ImGui::BeginPopupModal(kTitle, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted("Game files, picture and full screen are chosen in the setup window.\n"
                               "The game closes, then starts again at the title screen:\n"
                               "progress since your last save is lost.");
        if (!failed.empty()) {
            ImGui::TextUnformatted(failed.c_str());
        }
        ImGui::Spacing();
        if (ImGui::Button("Open the settings")) {
            failed = ed::restart_game(false, { "--setup" });
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

void menu_bar()
{
    if (!ImGui::BeginMainMenuBar()) {
        return;
    }
    if (ImGui::BeginMenu("Game")) {
        if (ImGui::MenuItem(paused ? "Resume" : "Pause", "F2")) {
            paused = !paused;
        }
        if (ImGui::MenuItem("Step one frame", "F3", false, paused)) {
            stepPending = true;
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Settings...")) {
            askSettings = true;
        }
        if (ImGui::MenuItem("Close the editor", "F1")) {
            open = false;
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Edit")) {
        ed::edits_menu();
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("View")) {
        ImGui::MenuItem(kGame, nullptr, &showGame);
        ImGui::MenuItem(kFrame, nullptr, &showFrame);
        ImGui::MenuItem(kVram, nullptr, &showVram);
        ImGui::MenuItem(ed::kGlobals, nullptr, &showGlobals);
        ImGui::MenuItem(ed::kInspector, nullptr, &showInspector);
        ImGui::MenuItem(ed::kEdits, nullptr, &showEdits);
        ImGui::MenuItem(ed::kRoom, nullptr, &showRoom);
        ImGui::MenuItem(ed::kBuilder, nullptr, &showBuilder);
        ImGui::MenuItem(ed::kScripts, nullptr, &showScripts);
        ImGui::MenuItem(ed::kOutliner, nullptr, &showOutliner);
        ImGui::MenuItem(ed::kDetails, nullptr, &showDetails);
        ImGui::Separator();
        ImGui::MenuItem("Live view while paused", nullptr, &liveView);
        if (ImGui::MenuItem("Reset the layout")) {
            resetLayout = true;
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Help")) {
        ImGui::MenuItem("Quick start", nullptr, &showHelp);
        ImGui::EndMenu();
    }
    ImGui::EndMainMenuBar();
}

void toolbar_separator()
{
    ImGui::SameLine(0, ImGui::GetStyle().ItemSpacing.x * 1.5f);
    ImVec2 p = ImGui::GetCursorScreenPos();
    float h = ImGui::GetFrameHeight();
    ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x, p.y + h * 0.15f), ImVec2(p.x, p.y + h * 0.85f),
        ImGui::GetColorU32(ImGuiCol_Separator), 1.0f);
    ImGui::Dummy(ImVec2(1, h));
    ImGui::SameLine(0, ImGui::GetStyle().ItemSpacing.x * 1.5f);
}

// The strip under the menu: the game's clock, undo, and what the Game
// panel shows. Every button has a tooltip with its shortcut.
void toolbar()
{
    ImGuiStyle& st = ImGui::GetStyle();
    float h = ImGui::GetFrameHeight() + st.WindowPadding.y;
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(st.WindowPadding.x, st.WindowPadding.y * 0.5f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::GetStyleColorVec4(ImGuiCol_MenuBarBg));
    if (ImGui::BeginViewportSideBar("##toolbar", ImGui::GetMainViewport(), ImGuiDir_Up, h, flags)) {
        if (ed::icon_button(paused ? "##play" : "##pause", paused ? ed::ICON_PLAY : ed::ICON_PAUSE, false,
                paused ? "Resume the game (F2)" : "Pause the game (F2)")) {
            paused = !paused;
        }
        ImGui::SameLine();
        if (ed::icon_button("##step", ed::ICON_STEP, false, "Advance one frame (F3)", paused)) {
            stepPending = true;
        }
        toolbar_separator();
        if (ed::icon_button("##undo", ed::ICON_UNDO, false, "Undo the last edit (Ctrl+Z)", ed::edits_can_undo())) {
            ed::edits_undo();
        }
        ImGui::SameLine();
        if (ed::icon_button("##redo", ed::ICON_REDO, false, "Redo (Ctrl+Y)", ed::edits_can_redo())) {
            ed::edits_redo();
        }
        toolbar_separator();
        if (ed::icon_button("##markers", ed::ICON_MARKERS, ed::markers_shown(),
                "Markers: actors, objects, chests and doors on the picture.\nClick one to select it.")) {
            ed::markers_show(!ed::markers_shown());
        }
        ImGui::SameLine();
        if (ed::icon_button("##wire", ed::ICON_WIRE, wireframe, "Wireframe: the edges of what the game draws")) {
            wireframe = !wireframe;
            if (host.wire_enable) {
                host.wire_enable(wireframe);
            }
        }
        ImGui::SameLine();
        if (ed::icon_button("##camera", ed::ICON_CAMERA, ed::camera_enabled(),
                "Free camera: hold the right mouse button over the picture to look,\n"
                "W A S D to move, Q E down and up, Shift faster")) {
            ed::camera_enable(!ed::camera_enabled());
        }
        if (host.pick_enable != nullptr) {
            ImGui::SameLine();
            if (ed::icon_button("##pick", ed::ICON_PICK, ed::pick_enabled(),
                    "Pixel pick: point at the picture to see what drew that pixel")) {
                ed::pick_set_enabled(host, !ed::pick_enabled());
            }
        }
        // The frame counter, right-aligned.
        char buf[64];
        snprintf(buf, sizeof buf, "%s  frame %ld", paused ? "Paused" : "Running", host.frame ? host.frame() : 0L);
        float w = ImGui::CalcTextSize(buf).x;
        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - w);
        ImGui::AlignTextToFramePadding();
        if (paused) {
            ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.35f, 1.0f), "%s", buf);
        } else {
            ImGui::TextDisabled("%s", buf);
        }
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
}

// The line at the bottom: where the game is, what is selected, and what
// the mouse can do where it is.
void status_bar()
{
    ImGuiStyle& st = ImGui::GetStyle();
    float h = ImGui::GetTextLineHeight() + st.WindowPadding.y;
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(st.WindowPadding.x, st.WindowPadding.y * 0.5f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::GetStyleColorVec4(ImGuiCol_MenuBarBg));
    if (ImGui::BeginViewportSideBar("##status", ImGui::GetMainViewport(), ImGuiDir_Down, h, flags)) {
        long zone = -1, room = -1;
        if (ed::read_num("vs_battle_spawnPoint.zndId", &zone) && ed::read_num("vs_battle_spawnPoint.mpdId", &room)
            && zone >= 0) {
            ImGui::Text("Zone %ld  Room %ld", zone, room);
        } else {
            ImGui::TextDisabled("Not in a room");
        }
        const std::string& sel = ed::scene_selected();
        if (!sel.empty()) {
            std::vector<ed::SceneObject> objs;
            ed::scene_collect(objs);
            for (const ed::SceneObject& o : objs) {
                if (o.path == sel) {
                    ImGui::SameLine(0, st.ItemSpacing.x * 3);
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ed::kSceneKindColours[o.kind]), "%s",
                        o.label.c_str());
                    break;
                }
            }
        }
        const std::string& hint = ed::status_hint_text();
        if (!hint.empty()) {
            ImGui::SameLine(0, st.ItemSpacing.x * 3);
            ImGui::TextDisabled("%s", hint.c_str());
        }
        char fps[32];
        snprintf(fps, sizeof fps, "%.0f fps", ImGui::GetIO().Framerate);
        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - ImGui::CalcTextSize(fps).x);
        ImGui::TextDisabled("%s", fps);
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    ed::status_hint(nullptr); // set again next frame by whoever owns the mouse
}

void help_window()
{
    if (!showHelp) {
        return;
    }
    ImGui::SetNextWindowSize(ImVec2(520, 0), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_FirstUseEver, ImVec2(0.5f, 0.5f));
    if (ImGui::Begin("Quick start", &showHelp, ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_AlwaysAutoResize)) {
        static const char* const rows[][2] = {
            { "F1", "Open or close the editor" },
            { "F2  /  F3", "Pause the game  /  advance one frame" },
            { "Click a marker", "Select an actor, object, chest or door" },
            { "Drag the arrows", "Move the selected actor (Ctrl: snap to tile centres)" },
            { "Right mouse + W A S D", "Look and fly with the free camera (Q E: down, up)" },
            { "Ctrl+Z  /  Ctrl+Y", "Undo  /  redo an edit" },
            { "Double-click a value", "Edit it (Inspector, Details)" },
        };
        ImGui::SeparatorText("Controls");
        if (ImGui::BeginTable("keys", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_PadOuterX)) {
            ImGui::TableSetupColumn("key", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableSetupColumn("what");
            for (const auto& r : rows) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(r[0]);
                ImGui::TableSetColumnIndex(1);
                ImGui::TextDisabled("%s", r[1]);
            }
            ImGui::EndTable();
        }
        ImGui::SeparatorText("Windows");
        ImGui::TextWrapped("Outliner: everything in the room. Details: the selected thing's values. "
                           "Room: chests, spawns, light. Edits: your changes, saved as a mod layer "
                           "(Edit > Save edits). Inspector, Globals and VRAM show the game's memory "
                           "for advanced work.");
        ImGui::Spacing();
        ImGui::TextDisabled("Windows can be dragged by their tab and docked anywhere; View > Reset the layout.");
    }
    ImGui::End();
}

void game_panel(uintptr_t game, int w, int h)
{
    if (!showGame) {
        return;
    }
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    if (ImGui::Begin(kGame, &showGame, ImGuiWindowFlags_NoScrollbar)) {
        ImVec2 avail = ImGui::GetContentRegionAvail();
        if (game != 0 && w > 0 && h > 0 && avail.x > 0 && avail.y > 0) {
            // The PS1 picture is 4:3 (or the --aspect shape) whatever its
            // horizontal resolution.
            int shapeW = 4, shapeH = 3;
            if (host.picture_shape != nullptr) {
                host.picture_shape(&shapeW, &shapeH);
            }
            float aspect = (float)shapeW / shapeH;
            float dw = avail.x, dh = avail.x / aspect;
            if (dh > avail.y) {
                dh = avail.y;
                dw = avail.y * aspect;
            }
            ImVec2 pos = ImGui::GetCursorPos();
            ImGui::SetCursorPos(ImVec2(pos.x + (avail.x - dw) * 0.5f, pos.y + (avail.y - dh) * 0.5f));
            ImVec2 origin = ImGui::GetCursorScreenPos();
            ImGui::Image(ImTextureRef((ImTextureID)game), ImVec2(dw, dh));
            bool hovered = ImGui::IsItemHovered();
            if (wireframe && host.wire_edges != nullptr) {
                // The edges of what the game drew, over its picture.
                static const ImU32 colours[3] = { IM_COL32(120, 255, 120, 150), IM_COL32(90, 220, 255, 150),
                    IM_COL32(255, 220, 90, 150) };
                int n = 0;
                const int16_t* e = host.wire_edges(&n);
                float kx = dw / w, ky = dh / h;
                ImDrawList* dl = ImGui::GetWindowDrawList();
                dl->PushClipRect(origin, ImVec2(origin.x + dw, origin.y + dh), true);
                for (int i = 0; i < n; ++i, e += 5) {
                    dl->AddLine(ImVec2(origin.x + e[0] * kx, origin.y + e[1] * ky),
                        ImVec2(origin.x + e[2] * kx, origin.y + e[3] * ky), colours[e[4] < 3 ? e[4] : 0]);
                }
                dl->PopClipRect();
            }
            if (!ed::pick_draw(host, origin, ImVec2(dw, dh), w, h) && !ed::builder_picking()) {
                ed::markers_draw(host, origin, ImVec2(dw, dh), w, h);
            }
            ed::builder_draw(host, origin, ImVec2(dw, dh), w, h);
            ed::scripts_draw(host, origin, ImVec2(dw, dh), w, h);
            ed::camera_input(hovered);
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

void frame_window()
{
    if (!showFrame) {
        return;
    }
    if (ImGui::Begin(kFrame, &showFrame)) {
        ImGui::SeparatorText("Markers");
        ed::markers_toggles();
        ImGui::SeparatorText("View");
        if (ImGui::Checkbox("Wireframe", &wireframe) && host.wire_enable) {
            host.wire_enable(wireframe);
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            ImGui::SetTooltip("The edges of what the game draws: green flat polygons,\n"
                              "blue textured polygons, yellow sprites. Paused: steps show it.");
        }
        ed::camera_ui();
        ImGui::SeparatorText("Tools");
        ed::pick_toggle(host);
    }
    ImGui::End();
}

void vram_window()
{
    if (!showVram || host.vram == nullptr) {
        return;
    }
    if (!ImGui::Begin(kVram, &showVram, ImGuiWindowFlags_HorizontalScrollbar)) {
        ImGui::End();
        return;
    }
    const int vw = host.vramW, vh = host.vramH;
    if (vramRgba.empty()) {
        vramRgba.resize((size_t)vw * vh);
    }
    if (renderer != nullptr && vramTex == nullptr) {
        vramTex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_STREAMING, vw, vh);
        if (vramTex != nullptr) {
            SDL_SetTextureScaleMode(vramTex, SDL_SCALEMODE_NEAREST);
        }
    }
    ImGui::SetNextItemWidth(120);
    ImGui::SliderFloat("Zoom", &vramZoom, 0.5f, 4.0f, "%.1fx");
    ImGui::SameLine();
    ImGui::Checkbox("Ignore transparency", &vramOpaque);
    if (vramTex != nullptr || (renderer == nullptr && host.texture_rgba != nullptr)) {
        for (size_t i = 0; i < vramRgba.size(); ++i) {
            vramRgba[i] = ps1_to_rgba(host.vram[i], vramOpaque);
        }
        ImTextureID id;
        if (vramTex != nullptr) {
            SDL_UpdateTexture(vramTex, nullptr, vramRgba.data(), vw * 4);
            id = (ImTextureID)(intptr_t)vramTex;
        } else {
            vramGl = host.texture_rgba(vramGl, vw, vh, vramRgba.data(), &vramGlSize);
            id = (ImTextureID)vramGl;
        }
        ImVec2 origin = ImGui::GetCursorScreenPos();
        ImGui::Image(ImTextureRef(id), ImVec2(vw * vramZoom, vh * vramZoom));
        if (ImGui::IsItemHovered()) {
            ImVec2 m = ImGui::GetMousePos();
            int x = (int)((m.x - origin.x) / vramZoom), y = (int)((m.y - origin.y) / vramZoom);
            if (x >= 0 && x < vw && y >= 0 && y < vh) {
                uint16_t p = host.vram[(size_t)y * vw + x];
                // Texture pages are 64 x 256 (16-bit units); palettes are
                // addressed by 16-pixel columns.
                ImGui::SetTooltip("x %d  y %d\npage %d (%d,%d)\nclut x %d\npixel 0x%04X  r %d g %d b %d%s", x, y,
                    (y / 256) * 16 + x / 64, x / 64 * 64, y / 256 * 256, x / 16 * 16, p, p & 31, (p >> 5) & 31,
                    (p >> 10) & 31, (p & 0x8000) ? "  stp" : "");
            }
        }
    }
    ImGui::End();
}

} // namespace

extern "C" int pc_editor_init(SDL_Window* w, SDL_Renderer* r, const PcEditorHost* h)
{
    if (ready || w == nullptr || h == nullptr || (r == nullptr && h->texture_rgba == nullptr)) {
        return ready;
    }
    window = w;
    renderer = r;
    host = *h;
    if (wireframe && host.wire_enable != nullptr) {
        host.wire_enable(1);
    }
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    // Keyboard navigation stays off: the game keeps the keyboard while the
    // editor is open, except while a text field is being typed in.
    // VS_EDITOR_NO_INI (QA): the default layout, nothing read or saved.
    char* pref = SDL_getenv("VS_EDITOR_NO_INI") ? nullptr : SDL_GetPrefPath("rood-reverse", "vagrantstory");
    if (pref != nullptr) {
        iniPath = std::string(pref) + "editor.ini";
        SDL_free(pref);
        io.IniFilename = iniPath.c_str();
    } else {
        io.IniFilename = nullptr;
    }
    ed::style_init(SDL_GetWindowDisplayScale(w) > 0 ? SDL_GetWindowDisplayScale(w) : 1.0f);
    showHelp = io.IniFilename == nullptr ? false : !SDL_GetPathInfo(iniPath.c_str(), nullptr); // first run
    bool backend = r != nullptr ? ImGui_ImplSDL3_InitForSDLRenderer(w, r) && ImGui_ImplSDLRenderer3_Init(r)
                                : ImGui_ImplSDL3_InitForOpenGL(w, SDL_GL_GetCurrentContext())
            && ImGui_ImplOpenGL3_Init("#version 330 core");
    if (!backend) {
        ImGui::DestroyContext();
        return 0;
    }
    ready = true;
    if (const char* t = SDL_getenv("VS_EDITOR_TEST_EDITS")) {
        const char* colon = strchr(t, ':');
        if (colon != nullptr) {
            testEditsFrame = atol(t);
            testEdits = colon + 1;
        }
    }
    if (SDL_getenv("VS_EDITOR_PICK") != nullptr) { // QA: the pixel pick on from the start
        ed::pick_set_enabled(host, true);
    }
    // VS_EDITOR_INSPECT=name,name: globals open in the Inspector (QA).
    if (const char* names = SDL_getenv("VS_EDITOR_INSPECT")) {
        std::string all(names);
        size_t start = 0;
        while (start <= all.size()) {
            size_t comma = all.find(',', start);
            std::string one = all.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            if (!one.empty()) {
                ed::inspector_open(one.c_str());
            }
            if (comma == std::string::npos) {
                break;
            }
            start = comma + 1;
        }
    }
    return 1;
}

extern "C" void pc_editor_shutdown(void)
{
    if (!ready) {
        return;
    }
    if (vramTex != nullptr) {
        SDL_DestroyTexture(vramTex);
        vramTex = nullptr;
    }
    if (renderer != nullptr) {
        ImGui_ImplSDLRenderer3_Shutdown();
    } else {
        ImGui_ImplOpenGL3_Shutdown();
    }
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    ready = false;
    open = false;
}

extern "C" int pc_editor_event(const SDL_Event* e)
{
    if (!ready) {
        return 0;
    }
    if (e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat) {
        switch (e->key.scancode) {
        case SDL_SCANCODE_F1:
            open = !open;
            if (!open) {
                paused = false; // the game never stays held behind a closed editor
                stepPending = false;
            }
            return 1;
        case SDL_SCANCODE_F2:
            if (open) {
                paused = !paused;
                return 1;
            }
            break;
        case SDL_SCANCODE_F3:
            if (open && paused) {
                stepPending = true;
                return 1;
            }
            break;
        default:
            break;
        }
    }
    if (!open) {
        return 0;
    }
    ImGui_ImplSDL3_ProcessEvent(e);
    ImGuiIO& io = ImGui::GetIO();
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_TEXT_INPUT:
        return io.WantCaptureKeyboard || io.WantTextInput || ed::camera_captures_keys();
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
    case SDL_EVENT_MOUSE_WHEEL:
        return 1; // the game has no mouse
    default:
        return 0; // key releases, gamepads, window events: the game too
    }
}

extern "C" int pc_editor_is_open(void) { return ready && open; }

void ed::request_step() { stepPending = true; }

extern "C" void pc_editor_set_open(int o)
{
    open = ready && o;
    if (!open) {
        paused = false;
        stepPending = false;
    }
}

void ed::preview_dirty() { viewDirty = true; }

bool ed::preview_view(int16_t m[9], int32_t t[3], uint32_t ctrl[3])
{
    if (!viewShown) {
        return false;
    }
    memcpy(m, viewM, sizeof viewM);
    memcpy(t, viewT, sizeof viewT);
    memcpy(ctrl, viewCtrl, sizeof viewCtrl);
    return true;
}

// The pixel pick decodes the packets of the shown picture in the game's
// memory: after an undo they would be other ones, so it keeps the picture.
extern "C" int pc_editor_preview(void)
{
    bool moved = ed::camera_moved();
    if (!liveView || !(moved || viewDirty) || ed::pick_enabled()) {
        return 0;
    }
    viewDirty = false;
    return 1;
}

extern "C" void pc_editor_preview_done(void)
{
    const uintptr_t view = 0x1F800014; // vs_scratch.viewMatrix
    memcpy(viewM, (const void*)view, sizeof viewM);
    memcpy(viewT, (const void*)(view + 20), sizeof viewT);
    memcpy(viewCtrl, &host.gte_ctrl[24], sizeof viewCtrl);
    viewShown = true;
}

extern "C" int pc_editor_hold(void)
{
    if (!ready || !open || !paused) {
        viewShown = false;
        viewDirty = false; // the running game shows it all
        ed::camera_moved();
        return 0;
    }
    if (stepPending) {
        stepPending = false;
        viewShown = false;
        return 0;
    }
    return 1;
}

extern "C" void pc_editor_render(uintptr_t game, int w, int h)
{
    if (!ready || !open) {
        return;
    }
    if (renderer != nullptr) {
        ImGui_ImplSDLRenderer3_NewFrame();
    } else {
        ImGui_ImplOpenGL3_NewFrame();
    }
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();

    menu_bar();
    settings_dialog();
    toolbar();
    status_bar();
    ImGuiID dock = ImGui::GetID("EditorDock");
    if (ImGui::DockBuilderGetNode(dock) == nullptr || resetLayout) {
        showGame = showFrame = showVram = showGlobals = showInspector = showEdits = showRoom = showBuilder = showScripts = true;
        showOutliner = showDetails = true;
        default_layout(dock);
        resetLayout = false;
    }
    ImGui::DockSpaceOverViewport(dock, ImGui::GetMainViewport());
    game_panel(game, w, h);
    frame_window();
    vram_window();
    ed::inspector_windows(&showGlobals, &showInspector);
    ed::edits_window(&showEdits);
    ed::room_window(&showRoom, host);
    ed::builder_tick(host);
    ed::builder_window(&showBuilder, host);
    ed::scripts_window(&showScripts, host);
    ed::outliner_window(&showOutliner);
    ed::details_window(&showDetails);
    help_window();
    if (focusDefaults > 0 && --focusDefaults == 0) {
        ImGui::SetWindowFocus(ed::kOutliner);
        ImGui::SetWindowFocus(ed::kDetails);
        ImGui::SetWindowFocus(kFrame);
        ImGui::SetWindowFocus(kGame);
    }
    static bool cameraSetup = (ed::camera_test_setup(), true);
    (void)cameraSetup;
    static const char* testSelect = SDL_getenv("VS_EDITOR_SELECT"); // QA: select this path
    if (testSelect != nullptr) {
        ed::scene_select(testSelect);
        testSelect = nullptr;
    }
    static int focusInspector = SDL_getenv("VS_EDITOR_INSPECT") ? 2 : 0; // QA: its tab in front
    if (focusInspector > 0 && --focusInspector == 0) {
        ImGui::SetWindowFocus(ed::kInspector);
    }
    static const char* sizeNamed = SDL_getenv("VS_EDITOR_WINDOW"); // QA: WxH, the window's size
    int sw = 0, sh = 0;
    if (sizeNamed && sscanf(sizeNamed, "%dx%d", &sw, &sh) == 2) {
        SDL_SetWindowSize(SDL_GetWindowFromID((SDL_WindowID)(intptr_t)ImGui::GetMainViewport()->PlatformHandle), sw, sh);
        sizeNamed = nullptr;
    }
    static int focusNamed = SDL_getenv("VS_EDITOR_FOCUS") ? 3 : 0; // QA: that window's tab in front
    if (focusNamed > 0 && --focusNamed == 0) {
        ImGui::SetWindowFocus(SDL_getenv("VS_EDITOR_FOCUS"));
    }
    if (testEditsWait > 0) {
        --testEditsWait;
    } else if (testEditsFrame >= 0 && host.frame && host.frame() >= testEditsFrame) {
        size_t start = 0;
        while (start < testEdits.size()) {
            size_t semi = testEdits.find(';', start);
            std::string one = testEdits.substr(start, semi == std::string::npos ? std::string::npos : semi - start);
            size_t eq = one.find('=');
            int actor;
            float tx, ty;
            if (sscanf(one.c_str(), "move:%d:%f:%f", &actor, &tx, &ty) == 3) {
                bool ok = ed::markers_test_move(host, actor, tx, ty);
                SDL_Log("editor: test move actor %d to %g,%g: %s", actor, tx, ty, ok ? "done" : "FAILED");
            } else if (one.rfind("scenemove:", 0) == 0) { // scenemove:ENTITY:x:z (a Details move)
                size_t c2 = one.rfind(':'), c1 = one.rfind(':', c2 - 1);
                bool ok = c1 > 10 && ed::scene_move(one.substr(10, c1 - 10), atoi(one.c_str() + c1 + 1),
                    atoi(one.c_str() + c2 + 1));
                SDL_Log("editor: test scene move %s: %s", one.c_str() + 10, ok ? "done" : "FAILED");
            } else if (one.rfind("spawn:", 0) == 0) { // spawn:remove:I, spawn:copy:I:X:Z
                bool ok = ed::spawn_test(one.c_str() + 6);
                SDL_Log("editor: test spawn %s: %s", one.c_str() + 6, ok ? "added" : "FAILED");
            } else if (one == "pause" || one == "resume") {
                paused = one == "pause";
                SDL_Log("editor: test %s at frame %ld", one.c_str(), host.frame());
            } else if (one.rfind("camera:", 0) == 0) { // camera:x,y,z,yaw,pitch or camera:off
                ed::camera_test(one.c_str() + 7);
                SDL_Log("editor: test camera %s", one.c_str() + 7);
            } else if (one.rfind("later:", 0) == 0) { // the rest N window pictures later
                testEditsWait = atoi(one.c_str() + 6);
                testEdits = semi == std::string::npos ? "" : testEdits.substr(semi + 1);
                break;
            } else if (one == "botcheck") {
                ed::botcheck_request();
                SDL_Log("editor: test bot check");
            } else if (one.rfind("pick:", 0) == 0 || one.rfind("pin:", 0) == 0) {
                int px = 0, py = 0;
                bool pin = one[1] == 'i' && one[2] == 'n';
                sscanf(one.c_str() + (pin ? 4 : 5), "%d:%d", &px, &py);
                SDL_Log("editor: test pick %d,%d: %s", px, py, ed::pick_describe(host, px, py, pin).c_str());
            } else if (one.rfind("save:", 0) == 0) {
                bool ok = ed::edits_save_layer_file(one.c_str() + 5);
                SDL_Log("editor: test save %s: %s", one.c_str() + 5, ok ? "done" : "FAILED");
            } else if (one == "undo") {
                ed::edits_undo();
                SDL_Log("editor: test undo");
            } else if (eq != std::string::npos) {
                bool ok = ed::edit_set(one.substr(0, eq), strtoull(one.c_str() + eq + 1, nullptr, 0));
                SDL_Log("editor: test edit %s: %s", one.c_str(), ok ? "applied" : "FAILED");
            }
            if (semi == std::string::npos) {
                break;
            }
            start = semi + 1;
        }
        if (testEditsWait == 0) {
            testEditsFrame = -1;
        }
    }

    ImGui::Render();
    if (renderer != nullptr) {
        SDL_SetRenderScale(renderer, ImGui::GetIO().DisplayFramebufferScale.x,
            ImGui::GetIO().DisplayFramebufferScale.y);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
    } else {
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    }
}

extern "C" int pc_editor_load_edits(const char* file) { return ed::layer_load(file) ? 1 : 0; }

extern "C" void pc_editor_tick(void) { ed::layer_tick(); }
