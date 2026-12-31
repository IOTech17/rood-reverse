/* --hud-4-3: in a wide picture (--aspect), the HUD keeps its 4:3 shape. The
 * game's drawing code says what belongs to it: from pc_hud(p, x) on, the
 * packets built at p and after it are a HUD part, squeezed towards screen x
 * (0-320; its side of the screen, or its own middle) by the OpenGL renderer;
 * pc_hud(p, -1) ends it. Unmarked packets fill the wide picture as before.
 * Meanwhile the GTE does not squeeze (the small map). */
#pragma once

/* The option, on only in a wide picture with the OpenGL renderer. */
extern int pc_hud_on;
/* The part being built (its x), -1 none. */
extern int pc_hud_x;

void pc_hud(const void* nextPrim, int x);
/* The frame is drawn: its marks are forgotten. */
void pc_hud_drawn(void);
