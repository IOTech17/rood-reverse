/* Game window and input (port/src/window.c, SDL3). */
#pragma once

/* Opens the window. Returns 0 if no display is available (the game then
 * runs headless). */
int pc_window_open(void);

/* Shows the current PS1 display and processes input. Called once per frame. */
void pc_window_present(void);

/* Processes window and input events only. */
void pc_window_poll_input(void);

void pc_window_close(void);
