// Shared between the editor's files (not part of the C interface).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include <map>
#include <string>
#include <vector>

#include "imgui.h"
#include "pc_editor.h"

namespace ed {

// Look and feel (style.cpp): fonts, theme, drawn icons, shared helpers.
void style_init(float scale);  // after CreateContext, before the backends
ImFont* mono_font();           // addresses and values (nullptr: the UI font)
void tooltip(const char* text); // for the item just drawn
enum Icon { ICON_PLAY, ICON_PAUSE, ICON_STEP, ICON_WIRE, ICON_CAMERA, ICON_MARKERS, ICON_PICK, ICON_UNDO, ICON_REDO };
bool icon_button(const char* id, Icon icon, bool active, const char* tip, bool enabled = true);
// The status bar's hint for what the mouse is doing now (set each frame).
void status_hint(const char* text);
const std::string& status_hint_text();
// Grey wrapped text for a window with nothing to show yet.
void empty_state(const char* text);
// State the toolbar shows and switches.
bool camera_enabled();
void camera_enable(bool on);
bool pick_enabled();
bool markers_shown();
void markers_show(bool on);
bool edits_can_undo();
bool edits_can_redo();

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
// Live view while paused: tells the next pc_editor_preview that the picture
// is out of date.
void preview_dirty();
// The view the shown picture was made with, when a preview made it: 1 fills
// m, t (vs_scratch.viewMatrix) and ctrl (GTE 24..26).
bool preview_view(int16_t m[9], int32_t t[3], uint32_t ctrl[3]);
bool camera_moved(); // since the last call
// Where the view is and a point it looks at, 1024 units ahead: the free
// camera's, or the game's. False before the game made a view.
bool camera_view(int eye[3], int look[3]);
void camera_test(const char* xyzyp);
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

// The room's objects (markers.cpp): what the markers, the Outliner and the
// Details window show. path is the object's data (opened in the Inspector,
// named by edits); entity, when set, its position record (EntityBase:
// position, lastPosition, currentTile), which a move writes: actors only
// (a crate also changes the floor heights of its tiles).
enum SceneKind { SK_ACTOR, SK_OBJECT, SK_CHEST, SK_DOOR, SK_KINDS };
struct SceneObject {
    int kind;
    std::string label;
    std::string path;
    int x, y, z; // world position
    std::string entity;
};
void scene_collect(std::vector<SceneObject>& out);
extern const char* const kSceneKindNames[SK_KINDS];
extern const ImU32 kSceneKindColours[SK_KINDS];
// The selected object (by path): shared by the markers, Outliner, Details.
const std::string& scene_selected();
void scene_select(const std::string& path);
// A number at a path, sign-extended by its size.
bool read_num(const std::string& path, long* v);
// Moves an entity to world x, z (y and its tile from the floor there), as
// one edit group (undo, saved with the room). False if it has no record.
bool scene_move(const std::string& entity, int x, int z);

// Free camera (camera.cpp): its checkbox (Frame window), its mouse and
// keys over the Game panel, and whether it holds the keys from the game.
void camera_ui();
void camera_input(bool gamePanelHovered);
bool camera_captures_keys();
void camera_test_setup();

// Spawn edits (spawns.cpp): removed or copied room spawn-list entries,
// saved in the layer file. spawn_parse_line takes a layer line if it is one.
bool spawn_parse_line(const char* line);
void spawn_layer_clear();
void spawn_write(FILE* f, bool withLayer);
int spawn_session_count();
bool spawn_test(const char* token); // QA: "remove:I", "copy:I:X:Z"
void spawns_ui();

// Outliner and Details windows (outliner.cpp).
void outliner_window(bool* show);
void details_window(bool* show);
extern const char* const kOutliner;
extern const char* const kDetails;

// Markers over the Game panel (markers.cpp).
void markers_draw(const PcEditorHost& host, ImVec2 origin, ImVec2 size, int gameW, int gameH);
void markers_toggles();
// World to game-picture pixels with the game's camera; false when behind it.
bool scene_project(const PcEditorHost& host, int x, int y, int z, float* sx, float* sy);
// Game-picture pixel to the room's floor point there (x, y, z); yHint is the
// height to start from (Ashley's). False when the ray misses the floor.
bool scene_floor_at(const PcEditorHost& host, float sx, float sy, int yHint, int out[3]);

// Room builder (builder.cpp): the room's 3D objects, a mod recipe (remove,
// copy from any room, import a model), build it and play it.
void builder_window(bool* show, const PcEditorHost& host);
void builder_draw(const PcEditorHost& host, ImVec2 origin, ImVec2 size, int gameW, int gameH);
// True while the builder waits for a click on the Game panel (markers hide).
bool builder_picking();
// An item's name from the disc's item list, with its number ("-" for 0)
// (room.cpp).
std::string item_label(const PcEditorHost& host, long id);
extern const char* const kBuilder;
// Restarts the program with its options (without --mod if dropMod) and add;
// returns only when that failed, with the reason.
std::string restart_game(bool dropMod, const std::vector<std::string>& add);
// Each frame, before the windows: opens the recipe, ends "Apply now".
void builder_tick(const PcEditorHost& host);
// Its "Apply now" button and status line, for the Scripts window.
void builder_apply_ui(const PcEditorHost& host);
void builder_status(const PcEditorHost& host);
// The open mod's changes to room scripts: script -1 is the entry script; at
// is a command's offset, or a text's number. nullptr: not changed. Setting
// the game's own value takes the change out.
// An event file (EVENT/0011.EVT) stands as room 11 of the zone kEventFiles.
const int kEventFiles = -2;
struct ScriptPlace {
    long zone, room;
    int script, at;
};
const int* script_setting(const ScriptPlace& p, const std::string& key);
void script_setting_change(const ScriptPlace& p, const std::string& command, const std::string& key, int v, int own);
const std::string* script_text(const ScriptPlace& p);
void script_text_change(const ScriptPlace& p, const std::string& text, const std::string& own);
// Commands taken out and added, new scripts, triggers taken out and added.
// step is the change's number in the mod, good until a change is dropped.
struct ScriptAdded {
    int step;
    std::string command;
    std::map<std::string, int> settings;
};
struct TriggerAdded {
    int step, script;
    std::string text; // what it waits for, in words
    int area[4];      // tiles x, z, w, h (w 0: none)
};
bool script_removed(const ScriptPlace& p);
void script_remove(const ScriptPlace& p, const std::string& command, bool on);
std::vector<ScriptAdded> script_added(const ScriptPlace& p); // the commands added before the one at p.at
void script_add(const ScriptPlace& p, const std::string& command, const std::map<std::string, int>& settings);
void script_added_set(int step, const std::string& key, int v);
int script_added_move(int step, int by); // -1 before, 1 after the next one there; its new number
std::vector<ScriptPlace> scripts_changed(); // the place of every change
std::vector<int> scripts_new(long zone, long room);
void script_new(long zone, long room, int script, bool on); // off: with all that was added to it
bool trigger_removed(long zone, long room, int i);
void trigger_remove(long zone, long room, int i, bool on);
std::vector<TriggerAdded> triggers_added(long zone, long room);
void trigger_add(long zone, long room, const std::string& json); // the recipe's form (scripttool.py)
void change_drop(int step);
bool ashley_tile(int* x, int* z);
bool ashley_at(int at[3]); // world position
// Shared with the other windows (builder.cpp): a shell-quoted string, the
// path of a port/tools script next to modbuild.py ("" if not found), and the
// room Ashley is in.
std::string shell_quoted(const std::string& s);
std::string port_tool(const char* name);
bool room_now(long* zone, long* room);
// A tile's floor height (markers.cpp), fallback when off the map.
int floor_height(int tx, int tz, int fallback);

// Lays out a flow chart (flow.cpp): boxes in rows from top to bottom, each
// below all that lead to it; an edge to an earlier box (a loop) goes around
// on the right. In: the boxes' sizes, in the script's order, and the edges.
// Out: the boxes' places, the edges' lines and the chart's size.
struct FlowBox {
    ImVec2 size, at;
};
struct FlowEdge {
    int from, to;
    std::vector<ImVec2> line; // from the box's bottom to the other's top
};
ImVec2 flow_layout(std::vector<FlowBox>& boxes, std::vector<FlowEdge>& edges, float gap);

// Scripts (scripts.cpp): the room's event triggers and scripts, decoded by
// port/tools/scripttool.py, their settings and texts changed in the open
// mod; trigger tiles drawn over the Game panel.
void scripts_window(bool* show, const PcEditorHost& host);
void scripts_draw(const PcEditorHost& host, ImVec2 origin, ImVec2 size, int gameW, int gameH);
extern const char* const kScripts;
// QA (builder.cpp tokens scriptset:, scripttext:): false while the room is read.
bool scripts_test_edit(const char* token);
// A command's plain name, from its name in recipes (that, if not known).
std::string script_title(const std::string& name);
// QA: moves actor i to a game-picture point as a drag would.
bool markers_test_move(const PcEditorHost& host, int actor, float sx, float sy);

} // namespace ed
