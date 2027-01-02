/* --hud-4-3: in a wide picture (--aspect), the HUD keeps its 4:3 shape. The
 * game's drawing code says what belongs to it: from pc_hud(p, x) on, the
 * packets built at p and after it are a HUD part, squeezed towards screen x
 * (0-320; its side of the screen, or its own middle) by the OpenGL renderer;
 * pc_hud(p, -1) ends it. Unmarked packets fill the wide picture as before,
 * and a part's flat bars that reach the picture's edge still do.
 * Meanwhile the GTE does not squeeze (the small map). */
#pragma once

/* The option, on only in a wide picture with the OpenGL renderer. */
extern int pc_hud_on;
/* The part being built (its x), -1 none. */
extern int pc_hud_x;

void pc_hud(const void* nextPrim, int x);
/* 1 while the whole picture is flat (title, loading screen, credits); 2, 3: it
 * still shows, while the first pictures in 3D are drawn. */
extern int pc_hud_flat;
/* The shape to show the picture in: 4:3 for those and movies (with the
 * option), else --aspect. */
void pc_picture_shape(int* w, int* h);
/* Its place in a window of winW x winH pixels. */
void pc_picture_area(int winW, int winH, int* x, int* y, int* w, int* h);
/* Where screen x of a part squeezed towards at is in the wide picture. */
int pc_hud_edge(int x, int at);
/* The screen x (0-320) whose place, squeezed towards at, is nearest to x. */
int pc_hud_unsqueeze(int x, int at);
/* The frame is drawn: its marks are forgotten. */
void pc_hud_drawn(void);
