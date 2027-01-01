/* Video timing layer (port/src/timing.c): emulated NTSC vertical blanks. */
#pragma once

void pc_timing_init(void);

/* Runs vblank work (CD interrupts, the game's VSyncCallback) for every blank
 * elapsed on the host clock. Safe to call often from polling loops. */
void pc_timing_poll(void);

/* The vertical blanks so far. */
long pc_timing_blanks(void);

/* Called after each VSync wait: the renderer presents the frame there. */
void pc_timing_set_present_hook(void (*hook)(void));
/* Called at each vertical blank in the middle of such a wait. */
void pc_timing_set_blank_hook(void (*hook)(void));
