/* In-game editor (F1), a Dear ImGui overlay over the SDL3 window.
 *
 * Built as its own shared library (port/editor): its state (Dear ImGui's
 * context, C++ statics) then lives outside the executable's .data/.bss, so
 * save states never write or overwrite it. The executable only calls this C
 * interface, and gives the editor what it may look at through PcEditorHost
 * (no symbol of the executable is used by the library).
 *
 * The editor is a front end: it must not change the game unless the user
 * edits something. Closed, it draws nothing and takes no input.
 */
#pragma once

#include <SDL3/SDL.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The library is built with hidden symbols: only this interface is exported. */
#define PC_EDITOR_API __attribute__((visibility("default")))

typedef struct PcEditorHost {
    const uint16_t* vram;  /* PC_VRAM_W x PC_VRAM_H, 16-bit PS1 pixels */
    int vramW, vramH;
    long (*frame)(void);   /* frames shown since boot */
    /* Reads a file of the user's disc ("MENU/ITEMNAME.BIN") into a new
     * malloc'd buffer: returns its size, 0 if missing. */
    uint32_t (*read_disc_file)(const char* path, void** data);
    /* Saves a state at the next frame boundary (pc_state_request_save). */
    void (*save_state)(const char* path);
    /* The GTE control registers (OFX 24, OFY 25, H 26): the game's projection. */
    const uint32_t* gte_ctrl;
    /* Pixel pick: turns the record on (or off), and returns what drew the
     * displayed picture's pixel (x, y): a command address, 1 a fill, 2 an
     * image upload or copy, 0 nothing recorded yet (pc_gpu.h pc_gpu_pick). */
    void (*pick_enable)(int on);
    uintptr_t (*pick_at)(int x, int y);
    /* OpenGL window (NULL with SDL's renderer): creates (tex 0) or updates
     * an RGBA8 texture from packed 0xRRGGBBAA words; *allocated keeps its
     * size between calls. Returns the texture for ImGui. */
    uintptr_t (*texture_rgba)(uintptr_t tex, int w, int h, const void* rgba, int* allocated);
    /* OpenGL renderer (NULL otherwise): the texture pack name of the texels
     * u0..u1, v0..v1 of a page (VRAM x, y; depth 0 4-bit, 1 8-bit, 2 15-bit)
     * with the CLUT at clutX, clutY; 0 if unknown (pc_texpack.h). */
    int (*texture_name)(int pageX, int pageY, int depth, int clutX, int clutY, int u0, int v0, int u1, int v1,
        char* out, int size);
    /* The picture's shape (pc_gte.h pc_aspect_*): wider than 4:3, the game's
     * projection squeezes screen X by (4/3) / (aspectW/aspectH). */
    int aspectW, aspectH;
    /* Wireframe (pc_gpu.h pc_gpu_wire_*): turns the record on or off, and
     * returns the shown frame's edges (5 shorts each: x0, y0, x1, y1 in
     * picture pixels, kind 0 flat, 1 textured, 2 sprite). */
    void (*wire_enable)(int on);
    const int16_t* (*wire_edges)(int* count);
    /* The disc image the game runs from, and its --mod folder (NULL: none):
     * the Room builder builds mods from that disc. */
    const char* disc_path;
    const char* mod_dir;
    /* Uses the mod folder mod_dir (NULL: none) from now on and reloads the
     * room Ashley is in, at his place (pc_mods.h pc_room_reload_request). */
    void (*reload_room)(const char* mod_dir);
    /* The shape to show the game's picture in now (pc_hud.h). */
    void (*picture_shape)(int* w, int* h);
} PcEditorHost;

/* Free camera: called by the game when it builds its view (146C.c
 * vs_battle_updateViewMatrix). position, lookAt: its camera (VECTOR, world
 * units * ONE). Returns 1 after writing the editor's camera there; the game
 * then restores its own after building the view. */
PC_EDITOR_API int pc_editor_camera(int* position, int* lookAt);

/* Spawn edits (port/editor/spawns.cpp): called by the game right after it
 * loads a room's spawn list (146C.c loadMpdEnemySection): count 40-byte
 * entries. With out NULL, returns the edited list's length, or -1 when the
 * layer has no spawn edits for this room; then the game allocates that many
 * entries and calls again with out, which receives the edited list (the
 * return value: entries written). Works without a window (headless). */
PC_EDITOR_API int pc_editor_spawns(int zone, int room, const void* list, int count, void* out);

/* 0 if the editor cannot start (the game runs without it). renderer NULL:
 * an OpenGL 3.3 window, its context current. */
PC_EDITOR_API int pc_editor_init(SDL_Window* window, SDL_Renderer* renderer, const PcEditorHost* host);
PC_EDITOR_API void pc_editor_shutdown(void);

/* Every window event goes here first. Returns 1 when the editor took it and
 * the game must not see it (F1, mouse over the editor, text typing). Key
 * releases are never taken, so no game button stays held. */
PC_EDITOR_API int pc_editor_event(const SDL_Event* e);

PC_EDITOR_API int pc_editor_is_open(void);
PC_EDITOR_API void pc_editor_set_open(int open);

/* 1 while the editor holds the game at this frame (Pause). A Step request
 * returns 0 once, so exactly one frame runs. */
PC_EDITOR_API int pc_editor_hold(void);

/* Live view while paused: 1 when something changed since the last call (the
 * free camera, a value) and the picture should show it: the window then
 * runs a few frames and undoes them (pc_state.h pc_state_try). At the end
 * of those, before the undo, pc_editor_preview_done keeps their view for
 * the markers. */
PC_EDITOR_API int pc_editor_preview(void);
PC_EDITOR_API void pc_editor_preview_done(void);

/* While open: draws the whole window (dock space, the game picture as a
 * panel, the tools). game is the frame's texture (w x h): an SDL_Texture*
 * or a GL texture name. Does not present. */
PC_EDITOR_API void pc_editor_render(uintptr_t game, int w, int h);

/* Saved edits as a layer (--edits FILE), also without a window: room edits
 * are written each time their room's data loads, others once. Returns 0 if
 * the file cannot be read. pc_editor_tick runs once per frame. */
PC_EDITOR_API int pc_editor_load_edits(const char* file);
PC_EDITOR_API void pc_editor_tick(void);

#ifdef __cplusplus
}
#endif
