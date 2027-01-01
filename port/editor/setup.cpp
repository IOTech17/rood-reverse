// The setup window (pc_settings.h pc_setup_run): shown when the game has no
// usable disc yet, or asked for (--setup, the editor's Game menu). Four
// steps: the player's game files, the picture, the controls, and the rest. It
// runs before the game, in its own window, with SDL's renderer.
//
// The hardware renderers are tried first in a copy of the program (--probe),
// so a graphics driver that fails or crashes only makes its choice
// unavailable here.
#include "editor_internal.h"
#include "pc_pad.h"
#include "pc_settings.h"

#include "backends/imgui_impl_sdl3.h"
#include "backends/imgui_impl_sdlrenderer3.h"

#include <SDL3/SDL.h>

#include <atomic>
#include <mutex>
#include <thread>

namespace {

const ImVec4 kGood(0.45f, 0.80f, 0.50f, 1), kWarn(0.95f, 0.75f, 0.35f, 1), kBad(0.95f, 0.50f, 0.45f, 1);

PcSettings* settings;
const PcSetupHost* host;
SDL_Window* window;
SDL_Renderer* renderer;
int step;            // 0 game files, 1 picture, 2 controls, 3 finish
int result;          // of pc_setup_run
bool running;
std::string problem; // saving failed
std::atomic<bool> stopProbes { false };

// --- the game files ---

char typed[1024]; // the path field
int discState = -1; // PC_DISC_*, -1 nothing chosen yet
char discMessage[512];
std::thread verifier;
volatile int verifyPercent, verifyStop;
std::atomic<int> verifyState { -2 }; // -2 not run, -3 running, else pc_disc_verify's

void stop_verify()
{
    if (verifier.joinable()) {
        verifyStop = 1;
        verifier.join();
    }
    verifyState = -2;
}

void choose_disc(const std::string& path, bool verify)
{
    char image[1024];
    stop_verify();
    SDL_strlcpy(typed, path.c_str(), sizeof typed);
    discState = host->disc_check(typed, image, sizeof image, discMessage, sizeof discMessage);
    if (discState == PC_DISC_BAD) {
        settings->disc[0] = 0;
        return;
    }
    SDL_strlcpy(settings->disc, image, sizeof settings->disc);
    if (verify && discState == PC_DISC_GOOD) {
        verifyPercent = verifyStop = 0;
        verifyState = -3;
        verifier = std::thread([copy = std::string(image)] {
            verifyState = host->disc_verify(copy.c_str(), &verifyPercent, &verifyStop);
        });
    }
}

// --- file dialogs: the answer comes from another thread ---

enum Target { TO_DISC, TO_MOD, TO_PACK };
std::mutex answerLock;
std::vector<std::pair<Target, std::string>> answers;
std::string dialogError;

void SDLCALL dialog_done(void* user, const char* const* files, int)
{
    std::lock_guard<std::mutex> g(answerLock);
    if (files == nullptr) {
        dialogError = "No file window could be opened on this system. Drop the file here, or type its path.";
    } else if (files[0] != nullptr) {
        answers.push_back({ (Target)(intptr_t)user, files[0] });
    }
}

void ask_file()
{
    static const SDL_DialogFileFilter kinds[] = { { "Disc images (.bin, .cue)", "bin;cue;img;BIN;CUE;IMG" },
        { "All files", "*" } };
    SDL_ShowOpenFileDialog(dialog_done, (void*)(intptr_t)TO_DISC, window, kinds, 2, nullptr, false);
}

void ask_folder(Target t) { SDL_ShowOpenFolderDialog(dialog_done, (void*)(intptr_t)t, window, nullptr, false); }

void take_answers()
{
    std::vector<std::pair<Target, std::string>> list;
    {
        std::lock_guard<std::mutex> g(answerLock);
        list.swap(answers);
    }
    for (const auto& a : list) {
        if (a.first == TO_DISC) {
            choose_disc(a.second, true);
        } else {
            SDL_strlcpy(a.first == TO_MOD ? settings->mod : settings->texturePack, a.second.c_str(), 1024);
        }
    }
}

// --- the renderers of this machine ---

struct Probe {
    const char* option;
    std::atomic<int> state { 0 }; // 0 running, 1 works, 2 does not
    int samples = 0, maxScale = 1;
    std::string name;
    bool slow = false; // no graphics card behind it
} probes[2];

void probe(Probe* p)
{
    char* self = realpath("/proc/self/exe", nullptr);
    const char* args[] = { self != nullptr ? self : "/proc/self/exe", "--probe", p->option, nullptr };
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void*)args);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP);
    SDL_Process* child = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    int code = -1, at = 0;
    bool done = false;
    for (int waited = 0; child != nullptr && !done && !stopProbes && waited < 15000; waited += 20) { // a driver may hang
        done = SDL_WaitProcess(child, false, &code);
        if (!done) {
            SDL_Delay(20);
        }
    }
    if (child != nullptr && !done) {
        SDL_KillProcess(child, true);
        SDL_WaitProcess(child, true, &code);
        code = -1;
    }
    char* text = child != nullptr && code == 0 ? (char*)SDL_ReadProcess(child, nullptr, nullptr) : nullptr;
    const char* line = text != nullptr ? strstr(text, "probe: ") : nullptr;
    bool ok = line != nullptr && sscanf(line, "probe: %d %d %n", &p->samples, &p->maxScale, &at) >= 2 && at > 0;
    if (ok) {
        p->name.assign(line + at, strcspn(line + at, "\r\n"));
        for (const char* soft : { "llvmpipe", "softpipe", "SwiftShader" }) {
            p->slow |= p->name.find(soft) != std::string::npos;
        }
    }
    SDL_free(text);
    SDL_DestroyProcess(child);
    free(self);
    p->state = ok ? 1 : 2;
}

Probe* chosen_probe() { return settings->renderer == PC_RENDER_SOFTWARE ? nullptr : &probes[settings->renderer - 1]; }

// --- widgets ---

void hint(const char* text)
{
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

void coloured(const ImVec4& c, const char* text)
{
    ImGui::PushStyleColor(ImGuiCol_Text, c);
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

float column() { return ImGui::GetFontSize() * 11.0f; }

void row(const char* label)
{
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(column());
}

// Text under a control, in its column.
void row_hint(const char* text)
{
    ImGui::Indent(column());
    hint(text);
    ImGui::Unindent(column());
    ImGui::Spacing();
}

void check(const char* label, int* value, const char* help)
{
    bool on = *value != 0;
    row(label);
    ImGui::PushID(label);
    if (ImGui::Checkbox("##on", &on)) {
        *value = on;
    }
    ImGui::PopID();
    row_hint(help);
}

// A value out of a few, as buttons side by side.
void pick(const char* label, int* value, const int* values, const char* const* names, int count, int most)
{
    row(label);
    ImGui::PushID(label);
    for (int i = 0; i < count; ++i) {
        ImGui::BeginDisabled(values[i] > most);
        if (ImGui::RadioButton(names[i], *value == values[i])) {
            *value = values[i];
        }
        ImGui::EndDisabled();
        if (i + 1 < count) {
            ImGui::SameLine();
        }
    }
    ImGui::PopID();
}

void folder(const char* label, char* path, Target t, const char* help)
{
    row(label);
    ImGui::PushID(label);
    float buttons = ImGui::GetFontSize() * 11.0f;
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - buttons);
    ImGui::InputTextWithHint("##path", "none", path, 1024);
    ImGui::SameLine();
    if (ImGui::Button("Choose...")) {
        ask_folder(t);
    }
    ImGui::SameLine();
    if (ImGui::Button("None")) {
        path[0] = 0;
    }
    ImGui::PopID();
    SDL_PathInfo info;
    if (path[0] != 0 && (!SDL_GetPathInfo(path, &info) || info.type != SDL_PATHTYPE_DIRECTORY)) {
        ImGui::Indent(column());
        coloured(kWarn, "This folder does not exist: it will be ignored.");
        ImGui::Unindent(column());
    }
    row_hint(help);
}

// --- the steps ---

void files_step()
{
    ImGui::TextWrapped("The port contains no game files: it plays from your own copy of Vagrant Story. "
                       "Choose the image of your disc.");
    ImGui::Spacing();
    if (ImGui::Button("Choose the disc image...")) {
        ask_file();
    }
    ImGui::SameLine();
    if (ImGui::Button("Choose its folder...")) {
        ask_folder(TO_DISC);
    }
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    hint("or drop it on this window");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputTextWithHint("##disc", "or type its path here, then Enter", typed, sizeof typed,
            ImGuiInputTextFlags_EnterReturnsTrue)) {
        choose_disc(typed, true);
    }
    {
        std::lock_guard<std::mutex> g(answerLock);
        if (!dialogError.empty()) {
            coloured(kWarn, dialogError.c_str());
        }
    }
    ImGui::Spacing();
    if (discState >= 0) {
        coloured(discState == PC_DISC_GOOD ? kGood : discState == PC_DISC_UNSURE ? kWarn : kBad, discMessage);
        int v = verifyState;
        if (v == -3) {
            char text[64];
            SDL_snprintf(text, sizeof text, "Checking the whole file: %d %%", (int)verifyPercent);
            ImGui::ProgressBar(verifyPercent / 100.0f, ImVec2(-FLT_MIN, 0), text);
            hint("You can go on: this check does not hold you up.");
        } else if (v == 1) {
            coloured(kGood, "The whole file is identical to the copy the port was tested with.");
        } else if (v == 0) {
            coloured(kWarn, "The file differs from the copy the port was tested with. It may be damaged or changed. "
                            "You can play with it, but if the game shows errors or stops, copy your disc again.");
        } else if (v == -1) {
            coloured(kBad, "The file could not be read to its end. Its drive may be failing or disconnected.");
        }
    }
    ImGui::Spacing();
    ImGui::SeparatorText("What works");
    hint("Works: the US version (SLUS-01040) as a raw image, .bin (or .img) with 2352 bytes per sector, alone or with its .cue.\n"
         "Does not work: Japanese and European versions, .iso, .chd, .pbp, .ecm, archives, and folders of files taken "
         "out of the disc.\n"
         "Your file is only read, never changed or copied.");
}

void picture_step()
{
    static const char* const kNames[] = { "Software", "OpenGL", "Vulkan" };
    for (int i = 0; i < 3; ++i) {
        Probe* p = i > 0 ? &probes[i - 1] : nullptr;
        int state = p != nullptr ? (int)p->state : 1;
        if (i == 0) {
            row("Drawn by");
        } else {
            ImGui::SetCursorPosX(column());
        }
        ImGui::BeginDisabled(state != 1);
        if (ImGui::RadioButton(kNames[i], settings->renderer == i)) {
            settings->renderer = i;
        }
        ImGui::EndDisabled();
        ImGui::SameLine(column() + ImGui::GetFontSize() * 7.0f);
        ImGui::BeginDisabled();
        ImGui::TextUnformatted(i == 0 ? "the original picture, on any computer"
                : state == 0         ? "checking this computer..."
                : state == 2         ? "does not work on this computer"
                : p->slow            ? "works, but slowly: no graphics card driver"
                                     : p->name.c_str());
        ImGui::EndDisabled();
    }
    ImGui::Spacing();

    Probe* p = chosen_probe();
    const bool hardware = p != nullptr;
    if (!hardware) {
        row_hint("The settings greyed out below need OpenGL or Vulkan.");
    }
    ImGui::BeginDisabled(!hardware);
    static const int kScales[] = { 1, 2, 3, 4, 6, 8 };
    static const char* const kScaleNames[] = { "1x (PS1)", "2x", "3x", "4x", "6x", "8x" };
    pick("Resolution", &settings->scale, kScales, kScaleNames, 6, hardware && p->state == 1 ? p->maxScale : 8);
    row_hint("How finely the 3D is drawn. 4x is about 1280 x 960. Higher needs a stronger graphics card.");
    static const int kSamples[] = { 0, 2, 4, 8 };
    static const char* const kSampleNames[] = { "Off", "2x", "4x", "8x" };
    pick("Anti-aliasing", &settings->antialias, kSamples, kSampleNames, 4,
        hardware && p->state == 1 ? SDL_max(p->samples, 0) : 8);
    row_hint("Smooths the jagged edges of 3D shapes.");
    static const int kFilters[] = { 0, 1, 2 };
    static const char* const kFilterNames[] = { "Off (sharp pixels)", "Bilinear", "Trilinear" };
    pick("Texture filter", &settings->textureFilter, kFilters, kFilterNames, 3, 2);
    row_hint("Off keeps the game's textures as they were drawn. Bilinear blurs their pixels together: the big change. "
             "Trilinear also calms the flicker of distant ones.");
    static const int kAniso[] = { 0, 2, 4, 8, 16 };
    static const char* const kAnisoNames[] = { "Off", "2x", "4x", "8x", "16x" };
    ImGui::BeginDisabled(settings->textureFilter == 0);
    pick("Anisotropic", &settings->anisotropy, kAniso, kAnisoNames, 5, 16);
    ImGui::EndDisabled();
    row_hint(settings->textureFilter == 0 ? "Needs a texture filter."
                                          : "Keeps slanted floors and walls clear in the distance. The game's textures are small: "
                                            "2x or 4x bring a slight change, 8x and 16x almost none.");
    check("Steady textures", &settings->steadyTextures,
        "Textures follow walls and floors exactly. Off: they bend and shake as the view moves, as on the PS1.");
    check("In-between pictures", &settings->inBetween,
        "Twice the pictures: 60 a second instead of 30, for smoother motion. Cuts, menus and some effects stay at 30. "
        "The game itself runs as before.");
    check("Smooth text", &settings->smoothText,
        "Letters, text boxes and lines at the picture's resolution. Not at 1x or with PS1 colours.");
    check("Clean movies", &settings->cleanMovies,
        "The movies without the blocks and ripples of their compression, enlarged smoothly.");
    check("PS1 colours", &settings->ps1Colours, "The console's 32 shades per colour, with visible steps. Off: smooth shades.");
    ImGui::EndDisabled();

    ImGui::BeginDisabled(hardware);
    check("PS1 dithering", &settings->dither, "The console's dot pattern over shaded surfaces. Software only.");
    ImGui::EndDisabled();

    static const int kShapes[][2] = { { 4, 3 }, { 16, 10 }, { 16, 9 }, { 21, 9 } };
    row("Picture shape");
    for (int i = 0; i < 4; ++i) {
        char name[32];
        SDL_snprintf(name, sizeof name, i == 0 ? "%d:%d (PS1)" : "%d:%d", kShapes[i][0], kShapes[i][1]);
        if (ImGui::RadioButton(name, settings->aspectW * kShapes[i][1] == settings->aspectH * kShapes[i][0])) {
            settings->aspectW = kShapes[i][0];
            settings->aspectH = kShapes[i][1];
        }
        if (i < 3) {
            ImGui::SameLine();
        }
    }
    row_hint("Wider shapes show more of the 3D world at the sides. Without the next option, all that is flat is stretched.");
    const bool wide = settings->aspectW * 3 > settings->aspectH * 4;
    ImGui::BeginDisabled(!hardware || !wide);
    check("Unstretched HUD", &settings->hud43,
        !wide ? "Only for shapes wider than 4:3." : "Gauges, menus, text boxes, the title and movies keep their 4:3 proportions.");
    ImGui::EndDisabled();
}

// --- the buttons ---

// A question "press a key / a button" for one button of the pad. While it is
// open, and until the controller is let go, neither reaches the window's own
// controls (wait_for_button).
int asked = -1;    // PC_BTN_* bit number, -1 none
bool askedPad;     // the controller's button, else the key
Uint64 askedUntil; // so that it also ends without a keyboard
const char* refused = nullptr;

SDL_Gamepad* controller() // the one in use: the last plugged in
{
    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    SDL_Gamepad* pad = count > 0 ? SDL_GetGamepadFromID(ids[count - 1]) : nullptr;
    SDL_free(ids);
    return pad;
}

// What is written on the controller's button.
std::string pad_button_name(SDL_Gamepad* pad, int code)
{
    const SDL_GamepadType type = pad != nullptr ? SDL_GetGamepadType(pad) : SDL_GAMEPAD_TYPE_UNKNOWN;
    const bool sony = type == SDL_GAMEPAD_TYPE_PS3 || type == SDL_GAMEPAD_TYPE_PS4 || type == SDL_GAMEPAD_TYPE_PS5;
    const bool nintendo = type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO || type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR;
    auto by = [&](const char* s, const char* n, const char* other) { return std::string(sony ? s : nintendo ? n : other); };
    if (code == PC_UNBOUND) {
        return "none";
    }
    if (code == PC_PAD_TRIGGER + SDL_GAMEPAD_AXIS_LEFT_TRIGGER) {
        return by("L2", "ZL", "LT");
    }
    if (code == PC_PAD_TRIGGER + SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) {
        return by("R2", "ZR", "RT");
    }
    switch (pad != nullptr ? SDL_GetGamepadButtonLabel(pad, (SDL_GamepadButton)code) : SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN) {
    case SDL_GAMEPAD_BUTTON_LABEL_A: return "A";
    case SDL_GAMEPAD_BUTTON_LABEL_B: return "B";
    case SDL_GAMEPAD_BUTTON_LABEL_X: return "X";
    case SDL_GAMEPAD_BUTTON_LABEL_Y: return "Y";
    case SDL_GAMEPAD_BUTTON_LABEL_CROSS: return "Cross";
    case SDL_GAMEPAD_BUTTON_LABEL_CIRCLE: return "Circle";
    case SDL_GAMEPAD_BUTTON_LABEL_SQUARE: return "Square";
    case SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE: return "Triangle";
    default: break;
    }
    switch (code) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return "Bottom button";
    case SDL_GAMEPAD_BUTTON_EAST: return "Right button";
    case SDL_GAMEPAD_BUTTON_WEST: return "Left button";
    case SDL_GAMEPAD_BUTTON_NORTH: return "Top button";
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return by("L1", "L", "LB");
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return by("R1", "R", "RB");
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return by("L3", "Left stick click", "Left stick click");
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return by("R3", "Right stick click", "Right stick click");
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return "D-pad up";
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return "D-pad down";
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return "D-pad left";
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return "D-pad right";
    case SDL_GAMEPAD_BUTTON_START: return type == SDL_GAMEPAD_TYPE_PS3 ? "Start" : by("Options", "+", "Menu");
    case SDL_GAMEPAD_BUTTON_BACK: return type == SDL_GAMEPAD_TYPE_PS3 ? "Select" : by(type == SDL_GAMEPAD_TYPE_PS5 ? "Create" : "Share", "-", "View");
    default: break;
    }
    const char* name = SDL_GetGamepadStringForButton((SDL_GamepadButton)code);
    return name != nullptr ? name : "?";
}

// As printed on this keyboard (the file has the key's place, as on a US one).
std::string key_name(int code)
{
    if (code == PC_UNBOUND) {
        return "none";
    }
    const char* name = SDL_GetKeyName(SDL_GetKeyFromScancode((SDL_Scancode)code, SDL_KMOD_NONE, false));
    return name[0] != 0 ? name : SDL_GetScancodeName((SDL_Scancode)code);
}

void ask_button(int button, bool pad)
{
    asked = button;
    askedPad = pad;
    askedUntil = SDL_GetTicks() + 8000;
    refused = nullptr;
}

// 1: the event belongs to the question, the window's controls do not get it.
bool answer_button(const SDL_Event& e)
{
    if (e.type == SDL_EVENT_GAMEPAD_ADDED) {
        SDL_OpenGamepad(e.gdevice.which);
    }
    if (asked < 0) {
        return false;
    }
    int code = PC_UNBOUND;
    if (e.type == SDL_EVENT_KEY_DOWN) {
        if (e.key.scancode == SDL_SCANCODE_ESCAPE) {
            asked = -1;
        } else if (!askedPad && !e.key.repeat) {
            if (host->key_free(e.key.scancode)) {
                code = e.key.scancode;
            } else {
                refused = "That key is used by the game window itself: choose another.";
            }
        }
    } else if (askedPad && e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        code = e.gbutton.button;
    } else if (askedPad && e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && e.gaxis.value > 16384
        && (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || e.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)) {
        code = PC_PAD_TRIGGER + e.gaxis.axis;
    } else if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        asked = -1;
    } else {
        return false;
    }
    if (code != PC_UNBOUND) {
        (askedPad ? settings->pads : settings->keys)[asked] = code;
        asked = -1;
        refused = nullptr;
    }
    return true;
}

void wait_for_button()
{
    if (asked >= 0 && SDL_GetTicks() > askedUntil) {
        asked = -1;
    }
    bool held = asked >= 0;
    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    ImGuiIO& io = ImGui::GetIO();
    for (int i = 0; i < count && (io.ConfigFlags & ImGuiConfigFlags_NavEnableGamepad) == 0; ++i) {
        SDL_Gamepad* pad = SDL_GetGamepadFromID(ids[i]);
        for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) {
            held |= SDL_GetGamepadButton(pad, (SDL_GamepadButton)b);
        }
    }
    SDL_free(ids);
    if (held) {
        io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
    } else {
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    }
}

struct Button {
    int bit;
    const char* name;
};
// Two columns side by side.
const Button kButtons[] = { { 12, "Up" }, { 6, "Cross" }, { 14, "Down" }, { 5, "Circle" }, { 15, "Left" }, { 7, "Square" },
    { 13, "Right" }, { 4, "Triangle" }, { 11, "Start" }, { 2, "L1" }, { 8, "Select" }, { 3, "R1" }, { 9, "L3" }, { 0, "L2" },
    { 10, "R3" }, { 1, "R2" } };

// Warnings on one of the two columns of bindings; the same test colours its cells.
bool shared(const int* codes, int bit)
{
    int n = 0;
    for (int i = 0; i < PC_BUTTONS; ++i) {
        n += codes[i] != PC_UNBOUND && codes[i] == codes[bit];
    }
    return n > 1;
}

void warn_buttons(const int* codes, bool pad)
{
    std::string missing;
    for (const Button& b : kButtons) {
        // L3 does nothing in this game, and R3 does what Start does.
        if (codes[b.bit] == PC_UNBOUND && b.bit != 9 && b.bit != 10) {
            missing += (missing.empty() ? "" : ", ") + std::string(b.name);
        }
        if (!shared(codes, b.bit)) {
            continue;
        }
        std::string both;
        bool first = true;
        for (const Button& o : kButtons) {
            if (codes[o.bit] == codes[b.bit]) {
                first &= !both.empty() || o.bit == b.bit; // one line for each group
                both += (both.empty() ? "" : " and ") + std::string(o.name);
            }
        }
        if (first) {
            coloured(kWarn, ((pad ? pad_button_name(controller(), codes[b.bit]) : key_name(codes[b.bit]))
                + (pad ? " on the controller" : " on the keyboard") + " presses " + both + " at once.").c_str());
        }
    }
    if (!missing.empty()) {
        coloured(kWarn, ((pad ? "No button of the controller for: " : "No key for: ") + missing + ".").c_str());
    }
}

void buttons_table()
{
    SDL_Gamepad* pad = controller();
    if (ImGui::BeginTable("buttons", 6, ImGuiTableFlags_SizingStretchProp)) {
        for (int c = 0; c < 6; ++c) {
            ImGui::TableSetupColumn(nullptr, 0, c % 3 == 0 ? 0.6f : 1);
        }
        for (int c = 0; c < 6; ++c) { // plain text: a header would take a controller's focus
            ImGui::TableNextColumn();
            hint(c % 3 == 0 ? "Button" : c % 3 == 1 ? "Keyboard" : "Controller");
        }
        for (const Button& b : kButtons) {
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(b.name);
            for (int p = 0; p < 2; ++p) {
                const int* codes = p ? settings->pads : settings->keys;
                const bool open = asked == b.bit && askedPad == (p != 0);
                std::string text = open ? (p ? "press a button..." : "press a key...")
                    : p                 ? pad_button_name(pad, codes[b.bit])
                                        : key_name(codes[b.bit]);
                ImGui::TableNextColumn();
                ImGui::PushStyleColor(ImGuiCol_Text,
                    shared(codes, b.bit) ? kWarn : ImGui::GetStyleColorVec4(ImGuiCol_Text));
                text += "###" + std::to_string(b.bit * 2 + p); // the same control whatever its text
                if (ImGui::Button(text.c_str(), ImVec2(-1, 0))) {
                    ask_button(b.bit, p != 0);
                }
                ImGui::PopStyleColor();
            }
        }
        ImGui::EndTable();
    }
    if (refused != nullptr) {
        coloured(kWarn, refused);
    }
    warn_buttons(settings->keys, false);
    warn_buttons(settings->pads, true);
    if (ImGui::Button("Back to the default buttons")) {
        PcSettings d;
        host->defaults(&d);
        memcpy(settings->keys, d.keys, sizeof d.keys);
        memcpy(settings->pads, d.pads, sizeof d.pads);
        asked = -1;
        refused = nullptr;
    }
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    hint(asked >= 0 && askedPad && pad == nullptr ? "No controller is plugged in. Escape: leave it as it is."
            : asked >= 0                          ? "Escape: leave it as it is."
            : pad != nullptr                      ? SDL_GetGamepadName(pad)
                                                  : "No controller is plugged in.");
}

void percent(const char* label, int* value, int low, int high)
{
    row(label);
    ImGui::PushID(label);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.0f);
    ImGui::SliderInt("##value", value, low, high, "%d%%", ImGuiSliderFlags_AlwaysClamp);
    ImGui::PopID();
}

void controls_step()
{
    static const int kSticks[] = { PC_STICKS_OFF, PC_STICKS_PS1, PC_STICKS_CAMERA };
    static const char* const kStickNames[] = { "Off", "As on the PS1", "Right stick turns the camera" };
    hint("Choose a button of the game's pad, then press what you want for it. This window always keeps its own controls.\n"
         "F5 saves the moment, F9 goes back to it. F1 opens the editor; its Game menu brings you back to these settings.");
    ImGui::Spacing();
    buttons_table();
    ImGui::SeparatorText("Sticks of a controller");
    pick("Use them", &settings->sticks, kSticks, kStickNames, 3, PC_STICKS_CAMERA);
    row_hint(settings->sticks == PC_STICKS_OFF ? "The controller is a pad without sticks, as the game's first players had."
            : settings->sticks == PC_STICKS_PS1
            ? "The left stick walks in any direction, always at the same speed. The right stick pushed far opens the first-person view; "
              "both move the map."
            : "As on the PS1, but the right stick turns and tilts the camera instead. L1 and R1 still turn it in steps, and Start "
              "opens the first-person view. This is not in the original game.");
    ImGui::BeginDisabled(settings->sticks == PC_STICKS_OFF);
    percent("Dead zone", &settings->deadZone, 5, 80);
    row_hint("How far a stick moves before it counts. The game's own is 50%; raise it if something moves by itself.");
    ImGui::EndDisabled();
    ImGui::BeginDisabled(settings->sticks != PC_STICKS_CAMERA);
    percent("Camera speed", &settings->cameraSpeed, 25, 300);
    row_hint("100% is as fast as L1 and R1.");
    check("Invert left/right", &settings->invertX, "For the camera on the right stick.");
    check("Invert up/down", &settings->invertY, "For the camera on the right stick.");
    ImGui::EndDisabled();
}

void finish_step()
{
    static const int kModes[] = { 0, 1 };
    static const char* const kModeNames[] = { "Window", "Full screen" };
    pick("Start in", &settings->fullscreen, kModes, kModeNames, 2, 1);
    row_hint("F11 switches while playing.");
    check("Faster loading", &settings->fastLoading,
        "Rooms, menus and saves do not wait for the speed of the PS1's disc drive. Movies and music play as before.");
    ImGui::BeginDisabled(settings->renderer == PC_RENDER_SOFTWARE);
    folder("Texture pack", settings->texturePack, TO_PACK, settings->renderer == PC_RENDER_SOFTWARE
            ? "Needs OpenGL or Vulkan."
            : "A folder of replacement textures (.png), if you have one.");
    ImGui::EndDisabled();
    folder("Mod", settings->mod, TO_MOD, "A folder of new or changed rooms, if you have one.");
    ImGui::SeparatorText("Where things are kept");
    if (host->savesPath != nullptr) {
        hint((std::string("Your saves: ") + host->savesPath).c_str());
    }
    if (host->settingsPath != nullptr) {
        hint((std::string("These settings: ") + host->settingsPath).c_str());
    }
}

void finish()
{
    if (!host->save(settings)) {
        problem = "The settings could not be saved. Is the disk full, or the folder protected?";
        return;
    }
    result = 1;
    running = false;
}

void draw()
{
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::Begin("setup", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    static const char* const kSteps[] = { "1. Game files", "2. Picture", "3. Controls", "4. Start" };
    const bool usable = discState > PC_DISC_BAD;
    for (int i = 0; i < 4; ++i) {
        ImGui::BeginDisabled(i > 0 && !usable);
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(i == step ? ImGuiCol_ButtonActive : ImGuiCol_WindowBg));
        if (ImGui::Button(kSteps[i])) {
            step = i;
        }
        ImGui::PopStyleColor();
        ImGui::EndDisabled();
        ImGui::SameLine();
    }
    ImGui::NewLine();
    ImGui::Separator();
    if (host->notice != nullptr) {
        coloured(kWarn, host->notice);
    }
    if (!problem.empty()) {
        coloured(kBad, problem.c_str());
    }
    const float foot = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y * 2;
    ImGui::BeginChild("step", ImVec2(0, -foot), ImGuiChildFlags_NavFlattened);
    ImGui::Spacing();
    if (step == 0) {
        files_step();
    } else if (step == 1) {
        picture_step();
    } else if (step == 2) {
        controls_step();
    } else {
        finish_step();
    }
    ImGui::EndChild();
    ImGui::Separator();
    const float w = ImGui::GetFontSize() * 8.0f;
    if (ImGui::Button("Quit", ImVec2(w, 0))) {
        running = false;
    }
    ImGui::SameLine(ImGui::GetContentRegionMax().x - w * 2 - ImGui::GetStyle().ItemSpacing.x);
    ImGui::BeginDisabled(step == 0);
    if (ImGui::Button("Back", ImVec2(w, 0))) {
        --step;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!usable);
    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
    if (ImGui::Button(step < 3 ? "Next" : "Start the game", ImVec2(w, 0))) {
        if (step < 3) {
            ++step;
        } else {
            finish();
        }
    }
    ImGui::PopStyleColor();
    ImGui::EndDisabled();
    ImGui::End();
}

SDL_Joystick* testPad;

// VS_SETUP_TEST (QA): "disc=PATH;wait;step=1;set KEY=VALUE;shot=FILE;start", one a picture.
void run_test(std::string& todo, std::string& shot)
{
    size_t semi = todo.find(';');
    std::string one = todo.substr(0, semi);
    if (one == "wait" && (verifyState == -3 || probes[0].state == 0 || probes[1].state == 0)) {
        return;
    }
    todo = semi == std::string::npos ? "" : todo.substr(semi + 1);
    size_t eq = one.find('=');
    std::string value = eq == std::string::npos ? "" : one.substr(eq + 1);
    if (one.rfind("disc=", 0) == 0) {
        choose_disc(value, true);
        SDL_Log("setup: disc %d %s", discState, discMessage);
    } else if (one.rfind("step=", 0) == 0) {
        step = atoi(value.c_str());
    } else if (one.rfind("set ", 0) == 0 && eq != std::string::npos) {
        SDL_Log("setup: %s: %s", one.c_str(),
            host->set(settings, one.substr(4, eq - 4).c_str(), value.c_str()) ? "done" : "FAILED");
    } else if (one.rfind("askkey=", 0) == 0 || one.rfind("askpad=", 0) == 0) { // PC_BTN_* bit number
        ask_button(atoi(value.c_str()), one[3] == 'p');
    } else if (one.rfind("key=", 0) == 0) {
        SDL_Event e = {};
        e.type = SDL_EVENT_KEY_DOWN;
        e.key.scancode = SDL_GetScancodeFromName(value.c_str());
        e.key.key = SDL_GetKeyFromScancode(e.key.scancode, SDL_KMOD_NONE, true);
        e.key.down = true;
        e.key.windowID = SDL_GetWindowID(window);
        SDL_PushEvent(&e);
        e.type = SDL_EVENT_KEY_UP;
        e.key.down = false;
        SDL_PushEvent(&e);
    } else if (one.rfind("plug=", 0) == 0) { // VENDOR:PRODUCT, in hexadecimal
        SDL_VirtualJoystickDesc d;
        SDL_INIT_INTERFACE(&d);
        d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        d.naxes = SDL_GAMEPAD_AXIS_COUNT;
        d.nbuttons = SDL_GAMEPAD_BUTTON_MISC1;
        d.vendor_id = (Uint16)strtol(value.c_str(), nullptr, 16);
        d.product_id = (Uint16)strtol(value.c_str() + value.find(':') + 1, nullptr, 16);
        testPad = SDL_OpenJoystick(SDL_AttachVirtualJoystick(&d));
    } else if (one.rfind("down=", 0) == 0 || one.rfind("up=", 0) == 0) { // a button or a trigger
        SDL_GamepadAxis axis = SDL_GetGamepadAxisFromString(value.c_str());
        if (axis != SDL_GAMEPAD_AXIS_INVALID) {
            SDL_SetJoystickVirtualAxis(testPad, axis, one[0] == 'd' ? 32767 : -32768);
        } else {
            SDL_SetJoystickVirtualButton(testPad, SDL_GetGamepadButtonFromString(value.c_str()), one[0] == 'd');
        }
    } else if (one == "reset") {
        host->defaults(settings);
    } else if (one.rfind("shot=", 0) == 0) {
        shot = value;
    } else if (one == "state") {
        for (Probe& p : probes) {
            SDL_Log("setup: %s state %d samples %d scale %d %s", p.option, (int)p.state, p.samples, p.maxScale, p.name.c_str());
        }
        SDL_Log("setup: verify %d", (int)verifyState);
    } else if (one == "start" && discState > PC_DISC_BAD) {
        finish();
    } else if (one == "quit") {
        running = false;
    }
}

} // namespace

extern "C" int pc_setup_run(PcSettings* s, const PcSetupHost* h)
{
    settings = s;
    host = h;
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        return -1;
    }
    float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    scale = scale > 0 ? scale : 1.0f;
    if (!SDL_CreateWindowAndRenderer("Vagrant Story: setup", (int)(860 * scale), (int)(740 * scale), SDL_WINDOW_RESIZABLE,
            &window, &renderer)) {
        SDL_Quit();
        return -1;
    }
    SDL_SetRenderVSync(renderer, 1);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ed::style_init(scale);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    probes[0].option = "opengl";
    probes[1].option = "vulkan";
    std::thread prober([] {
        for (Probe& p : probes) {
            probe(&p);
        }
    });
    if (settings->disc[0] != 0) {
        choose_disc(settings->disc, false);
        step = discState > PC_DISC_BAD ? 1 : 0;
    }
    std::string test = SDL_getenv("VS_SETUP_TEST") != nullptr ? SDL_getenv("VS_SETUP_TEST") : "", shot;
    running = true;
    while (running) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (!answer_button(e)) {
                ImGui_ImplSDL3_ProcessEvent(&e);
            }
            if (e.type == SDL_EVENT_QUIT) {
                running = false;
            } else if (e.type == SDL_EVENT_DROP_FILE && e.drop.data != nullptr) {
                step = 0;
                choose_disc(e.drop.data, true);
            }
        }
        take_answers();
        wait_for_button();
        if (Probe* p = chosen_probe()) { // a saved choice this computer cannot do
            if (p->state == 2) {
                settings->renderer = PC_RENDER_SOFTWARE;
            } else if (p->state == 1) {
                settings->antialias = SDL_min(settings->antialias, p->samples);
                settings->scale = SDL_min(settings->scale, p->maxScale);
            }
        }
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        draw();
        ImGui::Render();
        SDL_SetRenderScale(renderer, ImGui::GetIO().DisplayFramebufferScale.x, ImGui::GetIO().DisplayFramebufferScale.y);
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        if (!shot.empty()) {
            SDL_Surface* pic = SDL_RenderReadPixels(renderer, nullptr);
            SDL_SaveBMP(pic, shot.c_str());
            SDL_DestroySurface(pic);
            shot.clear();
        }
        SDL_RenderPresent(renderer);
        if (!test.empty()) {
            run_test(test, shot);
        }
        SDL_Delay(8);
    }
    stop_verify();
    stopProbes = true;
    prober.join();
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return result;
}
