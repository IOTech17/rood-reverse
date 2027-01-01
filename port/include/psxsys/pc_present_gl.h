/* OpenGL presentation (port/src/present_gl.c), for the --gl window. */
#pragma once

#include <stdint.h>

/* Loads GL and builds the presentation; 0 on failure (GL unusable). */
int pc_present_gl_init(void);
/* Which picture the next calls make or draw: 0 the game's, 1 the one between
 * two of them (pc_between.h). */
void pc_present_gl_which(int which);
/* The game picture (8-bit RGB, w x h) for the next draws. */
/* smooth: its pixels are not to be seen as squares when it is enlarged. */
void pc_present_gl_upload(const uint8_t* rgb, int w, int h, int smooth);
/* The picture from a framebuffer's rectangle (the GL renderer's target). */
void pc_present_gl_from_fbo(unsigned fbo, int x, int y, int w, int h);
/* Clears the window, then draws the picture into its 4:3 area. */
void pc_present_gl_clear(int winW, int winH);
void pc_present_gl_draw(int winW, int winH);
/* The picture's texture (for the editor's Game panel). */
uintptr_t pc_present_gl_game_texture(void);
/* Creates (tex 0) or updates an RGBA8 texture for the editor from packed
 * 0xRRGGBBAA words (SDL_PIXELFORMAT_RGBA8888); *allocated
 * keeps its size between calls. Returns the texture. */
uintptr_t pc_present_gl_texture_rgba(uintptr_t tex, int w, int h, const void* rgba, int* allocated);
/* The window's pixels (8-bit RGB, top row first) into rgb. */
int pc_present_gl_read(int winW, int winH, uint8_t* rgb);
/* A framebuffer's rectangle (8-bit RGB, rows as stored) into rgb. */
int pc_present_gl_read_fbo(unsigned fbo, int x, int y, int w, int h, uint8_t* rgb);
