// "Check with the bot": the room as edited, played by the test bot.
//
// Saves a state of the game as it is now (edits included) and the edit
// list, then runs port/tools/bot.py headless and deterministic from that
// state with the edits as a layer, in the background. What the bot reports
// about this room (chests opened or refused, fights, doors, deaths, a stuck
// navigator) is shown when it finishes, with the log's path.
//
// Development builds only: it needs the source tree next to the build
// (EXE/../port/tools/bot.py) and python3.

#include "editor_internal.h"

#include "imgui.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <string>
#include <vector>

namespace ed {

namespace {

enum Phase { IDLE, SAVING, RUNNING, DONE };
Phase phase = IDLE;
SDL_Process* process;
std::string dir, statePath, editsPath, logPath, botPath, discPath;
long zone, room;
int waitFrames;
long startFrame; // the state continues the frame count: --frames is absolute
int frames = 15000;
bool requested; // botcheck_request (QA)
std::vector<std::string> report;
std::string status;

std::string exe_dir()
{
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) {
        return ".";
    }
    exe[n] = 0;
    std::string s(exe);
    return s.substr(0, s.rfind('/'));
}

void start_bot()
{
    std::string out = dir + "run";
    std::string nav = out + "/nav.json";
    SDL_CreateDirectory(out.c_str());
    remove(nav.c_str());
    std::string exe = exe_dir() + "/vagrantstory"; // the state loads only in the build that wrote it
    std::string fr = std::to_string(startFrame + frames);
    std::vector<const char*> args = { "python3", "-u", botPath.c_str(), "--fast", "--rest-risk", "0", "--qa-hp", "999",
        "--qa-mp", "999", "--qa-one-hit", "--frames", fr.c_str(), "--out", out.c_str(), "--nav-memory",
        nav.c_str(), "--exe", exe.c_str(), "--", "--load-state", statePath.c_str(), "--edits", editsPath.c_str(),
        "--disc", discPath.c_str(), nullptr };
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void*)args.data());
    logPath = out + "/bot.log";
    SDL_IOStream* log = SDL_IOFromFile(logPath.c_str(), "w");
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_REDIRECT);
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_POINTER, log);
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
    process = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    SDL_CloseIO(log); // the child keeps its own descriptor
    if (process == nullptr) {
        status = std::string("cannot start the bot: ") + SDL_GetError();
        phase = DONE;
        return;
    }
    status = "the bot is playing " + std::to_string(frames) + " frames from the saved state...";
    phase = RUNNING;
}

void read_report(int exitCode)
{
    report.clear();
    FILE* f = fopen(logPath.c_str(), "r");
    if (f == nullptr) {
        status = "no bot log";
        return;
    }
    char here[48], line[1024];
    snprintf(here, sizeof here, "zone %ld room %ld", zone, room);
    std::string last;
    bool inRoom = true; // the run starts in the checked room
    while (fgets(line, sizeof line, f) != nullptr) {
        line[strcspn(line, "\r\n")] = 0;
        if (strncmp(line, "[bot]", 5) == 0) {
            last = line;
        }
        if (line[0] != 'E') {
            continue;
        }
        if (strstr(line, "entered zone") != nullptr) {
            inRoom = strstr(line, here) != nullptr;
            report.push_back(line);
            continue;
        }
        if (inRoom || strstr(line, here) != nullptr || strstr(line, "died") != nullptr
            || strstr(line, "stuck") != nullptr) {
            std::string l = line;
            if (l.size() > 160) {
                l = l.substr(0, 157) + "...";
            }
            report.push_back(l);
        }
    }
    fclose(f);
    status = (last.empty() ? std::string("bot exited") : last) + "  (exit " + std::to_string(exitCode) + ")";
}

} // namespace

void botcheck_request() { requested = true; }

void botcheck_ui(const PcEditorHost& host, long z, long r)
{
    if (host.save_state == nullptr) {
        return;
    }
    if (phase == SAVING) {
        // The state is written at the next frame boundary: wait for it.
        if (--waitFrames <= 0 || access(statePath.c_str(), R_OK) == 0) {
            if (access(statePath.c_str(), R_OK) == 0) {
                start_bot();
            } else {
                status = "the state was not saved";
                phase = DONE;
            }
        }
    } else if (phase == RUNNING) {
        int code = 0;
        if (SDL_WaitProcess(process, false, &code)) {
            SDL_DestroyProcess(process);
            process = nullptr;
            read_report(code);
            phase = DONE;
        }
    }

    ImGui::BeginDisabled(phase == SAVING || phase == RUNNING);
    bool clicked = ImGui::Button("Check with the bot");
    if (requested && phase != SAVING && phase != RUNNING) {
        clicked = true;
        requested = false;
    }
    if (clicked) {
        botPath = exe_dir() + "/../port/tools/bot.py";
        if (access(botPath.c_str(), R_OK) != 0) {
            status = "no " + botPath + " (development builds only)";
            phase = DONE;
        } else {
            char* pref = SDL_GetPrefPath("rood-reverse", "vagrantstory");
            dir = std::string(pref ? pref : "./") + "botcheck/";
            SDL_free(pref);
            SDL_CreateDirectory(dir.c_str());
            statePath = dir + "start.vss";
            editsPath = dir + "edits.jsonl";
            remove(statePath.c_str());
            edits_save_layer_file(editsPath.c_str());
            zone = z;
            room = r;
            startFrame = host.frame ? host.frame() : 0;
            discPath = host.disc_path;
            host.save_state(statePath.c_str());
            request_step(); // if paused: the state is written at the next frame
            waitFrames = 600;
            status = "saving a state...";
            report.clear();
            phase = SAVING;
        }
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(90);
    ImGui::InputInt("frames", &frames, 1000, 5000);
    if (frames < 600) {
        frames = 600;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("The bot plays this many frames (60 a second) from now, headless, with the\n"
                          "edits as a layer; QA cheats on (999 HP/MP, one-hit kills).");
    }
    if (!status.empty()) {
        ImGui::TextWrapped("%s", status.c_str());
    }
    if (phase == DONE && !report.empty()) {
        if (ImGui::TreeNode("Bot report", "Bot report (%zu lines)  %s", report.size(), logPath.c_str())) {
            for (const std::string& l : report) {
                ImGui::TextUnformatted(l.c_str());
            }
            ImGui::TreePop();
        }
    }
}

} // namespace ed
