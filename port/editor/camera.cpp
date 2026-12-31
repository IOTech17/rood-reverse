// Free camera: the game draws the room from the editor's camera instead of
// its own. The game calls pc_editor_camera from vs_battle_updateViewMatrix
// (146C.c, PLATFORM_PC): the view is built from the editor's position and
// look-at point, and the game's own camera values are put back right after,
// so gameplay that depends on the camera (Ashley's controls) is unchanged.
//
// Over the Game panel: right mouse button held = look around, with W A S D
// to move, Q E down and up; the wheel moves forward and back; Shift: faster.
// World units: a floor tile is 128, y grows downwards.

#include "editor_internal.h"

#include "imgui.h"

#include <SDL3/SDL.h>

#include <math.h>
#include <stdio.h>
#include <string.h>

namespace ed {

namespace {

bool on;
bool fromGame = true; // take the game's camera at the next frame
float pos[3];
float yaw, pitch; // radians: yaw 0 looks along +z, pitch > 0 looks up
bool looking;     // right mouse button held over the Game panel
float gameEye[3], gameLook[3]; // the game's camera at its last view
bool gameSeen;
bool followSelected; // QA: VS_EDITOR_CAMERA=selected

const float kOne = 4096.0f; // the game's camera vectors are world units * ONE

void dir(float out[3])
{
    out[0] = sinf(yaw) * cosf(pitch);
    out[1] = -sinf(pitch);
    out[2] = cosf(yaw) * cosf(pitch);
}

} // namespace

bool camera_captures_keys() { return on && looking; }

bool camera_enabled() { return on; }

bool camera_moved()
{
    static float last[6];
    float now[6] = { on ? 1.0f : 0.0f, 0, 0, 0, 0, 0 };
    if (on) {
        now[1] = pos[0], now[2] = pos[1], now[3] = pos[2], now[4] = yaw, now[5] = pitch;
    }
    bool moved = (on && fromGame) || memcmp(last, now, sizeof now) != 0;
    memcpy(last, now, sizeof now);
    return moved;
}

bool camera_view(int eye[3], int look[3])
{
    float d[3];
    dir(d);
    bool free = on && !fromGame;
    for (int k = 0; k < 3; ++k) {
        eye[k] = (int)lrintf(free ? pos[k] : gameEye[k]);
        look[k] = (int)lrintf(free ? pos[k] + d[k] * 1024.0f : gameLook[k]);
    }
    return free || gameSeen;
}

void camera_test(const char* e)
{
    float y, p;
    on = sscanf(e, "%f,%f,%f,%f,%f", &pos[0], &pos[1], &pos[2], &y, &p) == 5;
    if (on) {
        yaw = y * 3.14159265f / 180.0f;
        pitch = p * 3.14159265f / 180.0f;
        fromGame = false;
    }
}

void camera_enable(bool v) { on = v; }

void camera_ui()
{
    ImGui::Checkbox("Free camera", &on);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        ImGui::SetTooltip("Over the Game panel: hold the right mouse button to look,\n"
                          "W A S D to move, Q E down and up, wheel forward and back,\n"
                          "Shift faster. The game's own camera is unchanged.");
    }
    if (on) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Back to the game's view")) {
            fromGame = true;
        }
        ImGui::TextDisabled("at %.0f, %.0f, %.0f  ", pos[0], pos[1], pos[2]);
    } else {
        fromGame = true;
    }
}

void camera_input(bool hovered)
{
    if (!on) {
        looking = false;
        return;
    }
    ImGuiIO& io = ImGui::GetIO();
    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
        looking = true;
    }
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Right)) {
        looking = false;
    }
    float d[3];
    dir(d);
    float speed = (io.KeyShift ? 4096.0f : 1024.0f) * io.DeltaTime;
    if (looking) {
        yaw += io.MouseDelta.x * 0.005f;
        pitch -= io.MouseDelta.y * 0.005f;
        pitch = pitch > 1.5f ? 1.5f : pitch < -1.5f ? -1.5f : pitch;
        float fwd = (float)(ImGui::IsKeyDown(ImGuiKey_W) - ImGui::IsKeyDown(ImGuiKey_S));
        float side = (float)(ImGui::IsKeyDown(ImGuiKey_D) - ImGui::IsKeyDown(ImGuiKey_A));
        float upDown = (float)(ImGui::IsKeyDown(ImGuiKey_E) - ImGui::IsKeyDown(ImGuiKey_Q));
        // right = forward x up, in the floor plane
        float rx = cosf(yaw), rz = -sinf(yaw);
        pos[0] += (d[0] * fwd + rx * side) * speed;
        pos[1] += d[1] * fwd * speed - upDown * speed;
        pos[2] += (d[2] * fwd + rz * side) * speed;
    }
    if (hovered && io.MouseWheel != 0.0f) {
        float step = io.MouseWheel * (io.KeyShift ? 512.0f : 128.0f);
        for (int k = 0; k < 3; ++k) {
            pos[k] += d[k] * step;
        }
    }
}

// QA: VS_EDITOR_CAMERA="x,y,z,yaw,pitch" (degrees) turns the free camera on
// there; "selected": above and behind the selected object, looking down.
void camera_test_setup()
{
    const char* e = SDL_getenv("VS_EDITOR_CAMERA");
    float y, p;
    if (e != nullptr && strcmp(e, "selected") == 0) {
        on = true;
        fromGame = false;
        followSelected = true;
        yaw = 0.0f;
        pitch = -55.0f * 3.14159265f / 180.0f;
    } else if (e != nullptr && sscanf(e, "%f,%f,%f,%f,%f", &pos[0], &pos[1], &pos[2], &y, &p) == 5) {
        yaw = y * 3.14159265f / 180.0f;
        pitch = p * 3.14159265f / 180.0f;
        on = true;
        fromGame = false;
    }
}

} // namespace ed

// position, lookAt: the game's camera (VECTOR, world units * ONE). Returns 1
// after writing the editor's camera there (the game restores its own).
extern "C" PC_EDITOR_API int pc_editor_camera(int* position, int* lookAt)
{
    using namespace ed;
    for (int k = 0; k < 3; ++k) {
        gameEye[k] = (float)position[k] / kOne;
        gameLook[k] = (float)lookAt[k] / kOne;
    }
    gameSeen = true;
    if (!on || !pc_editor_is_open()) {
        return 0;
    }
    if (fromGame) {
        float dx = (float)(lookAt[0] - position[0]), dy = (float)(lookAt[1] - position[1]);
        float dz = (float)(lookAt[2] - position[2]);
        for (int k = 0; k < 3; ++k) {
            pos[k] = (float)position[k] / kOne;
        }
        yaw = atan2f(dx, dz);
        pitch = atan2f(-dy, sqrtf(dx * dx + dz * dz));
        fromGame = false;
    }
    if (followSelected) {
        std::vector<SceneObject> all;
        scene_collect(all);
        for (const SceneObject& o : all) {
            if (o.path == scene_selected()) {
                pos[0] = (float)o.x;
                pos[1] = (float)o.y - 1100.0f;
                pos[2] = (float)o.z - 770.0f;
            }
        }
    }
    float d[3];
    dir(d);
    for (int k = 0; k < 3; ++k) {
        position[k] = (int)lrintf(pos[k] * kOne);
        lookAt[k] = (int)lrintf((pos[k] + d[k] * 1024.0f) * kOne);
    }
    return 1;
}
