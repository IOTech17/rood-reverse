// Shared between the editor's files (not part of the C interface).
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <string>

#include "imgui.h"
#include "pc_editor.h"

namespace ed {

// The inspector (inspector.cpp): Globals list and the value tree, from the
// type database written by port/tools/typedb.py (EXE.types).
void inspector_windows(bool* showGlobals, bool* showInspector);
extern const char* const kGlobals;
extern const char* const kInspector;
// Opens a global (by name) or a path in the Inspector.
void inspector_open(const char* name);

// Memory the editor may read: the process's readable mappings
// (/proc/self/maps), so a stale or garbage pointer is shown, never followed.
bool readable(uintptr_t addr, size_t size);

// A value named by a path (see resolve_path in inspector.cpp).
struct Location {
    uintptr_t addr = 0;
    uint32_t size = 0;
    int bitOffset = -1, bitSize = 0;
    bool scalar = false; // base type or enum: readable/writable as a number
    int type = -1;       // type id in the type database
};
bool resolve_path(const std::string& path, Location* out);
bool read_raw(const Location& loc, uint64_t* raw);
bool write_raw(const Location& loc, uint64_t raw);

// Edits (edits.cpp): every change is a command, undoable, kept by path in
// the session's edit list, which can be saved and applied again.
bool edit_set(const std::string& path, uint64_t raw);
// Edits between begin and end are one undo step (a move: x, y, z, tile).
void edit_group_begin();
void edit_group_end();
void edits_undo();
void edits_redo();
void edits_window(bool* show);
void edits_menu();
// The saved-edits layer: loaded from a file, applied by layer_tick each frame.
bool layer_load(const char* file);
// Writes the layer plus this session's edits (later ones win) to a file.
bool edits_save_layer_file(const char* file);
// Bot check of the current room (botcheck.cpp), drawn in the Room window.
void botcheck_ui(const PcEditorHost& host, long zone, long room);
// Lets one frame run while paused (a state save waits for a frame boundary).
void request_step();
void botcheck_request(); // as if the button was clicked (QA)
void layer_tick();
extern const char* const kEdits;

// The current room's chests and loot (room.cpp).
void room_window(bool* show, const PcEditorHost& host);
extern const char* const kRoom;
void room_focus(); // brings the Room window forward
// Game text (the game's own character set) to ASCII.
std::string game_text(const unsigned char* b, size_t n);

// The room's light (lights.cpp): its section in the Room window, and its
// floor triangles for the markers.
void lights_ui();
int lights_count();
bool lights_triangle(int i, int xz[6], unsigned char rgb[9], bool* upper);
void lights_hover(int i);

// Pixel pick (pick.cpp): what drew a pixel of the game picture.
void pick_toggle(const PcEditorHost& host);
bool pick_draw(const PcEditorHost& host, ImVec2 origin, ImVec2 size, int gameW, int gameH);
std::string pick_describe(const PcEditorHost& host, int x, int y, bool pin = false);
void pick_set_enabled(const PcEditorHost& host, bool on);

// Markers over the Game panel (markers.cpp).
void markers_draw(const PcEditorHost& host, ImVec2 origin, ImVec2 size, int gameW, int gameH);
void markers_toggles();
// QA: moves actor i to a game-picture point as a drag would.
bool markers_test_move(const PcEditorHost& host, int actor, float sx, float sy);

} // namespace ed
