/* Game window and input (port/src/window.c, SDL3). */
#pragma once

/* Opens the window. Returns 0 if no display is available (the game then
 * runs headless). */
int pc_window_open(void);

/* Shows the current PS1 display. Called once per frame. */
void pc_window_picture(void);

/* Waits while the editor pauses the game. Called once per frame. */
void pc_window_wait(void);

/* The next picture is drawn (146C.c): --in-between makes the one before it. */
void pc_picture_drawn(void);

/* --in-between: at a blank in the middle of a picture, the one halfway to
 * the next, if there is one. */
void pc_window_between(void);

/* Processes window and input events only. */
void pc_window_poll_input(void);

void pc_window_close(void);

/* --editor: the editor (F1) is open from the first frame. */
void pc_window_open_editor_at_start(void);

/* The window starts in full screen. */
void pc_window_fullscreen(int on);
/* The key and the controller's button of each button of the pad (PcSettings). */
void pc_window_buttons(const int* newKeys, const int* newPads);

/* --probe: tries renderer 1 (OpenGL) or 2 (Vulkan); 1 if it works. */
int pc_window_probe(int renderer);

/* --window-shot FRAME FILE: saves the whole window (PPM) at that frame. */
void pc_window_shot_at(long frame, const char* path);

/* --gl, --vulkan: a window drawn by the hardware renderer at scale (exact:
 * PS1 colours), renderer 1 with OpenGL 3.3, 2 with Vulkan; 0: the software
 * GPU's picture in an OpenGL window. Falls back to SDL's renderer. */
void pc_window_use_gl(int renderer, int scale, int exact);
