/* PS1 GPU emulation (port/src/gpu.c) and frame output.
 *
 * The game builds GPU command packets in RAM and hands them to libgpu
 * (DrawOTag/DrawPrim). This module executes them against an emulated
 * 1024x512 16-bit VRAM with a software rasterizer that follows the hardware
 * rules (affine texturing, CLUTs, semi-transparency, mask bit, dithering).
 *
 * It is the reference implementation: the OpenGL and Vulkan renderers will be
 * validated against its output.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define PC_VRAM_W 1024
#define PC_VRAM_H 512

/* Display configuration set by PutDispEnv / SetDispMask. */
typedef struct {
    int x, y;      /* top-left of the displayed area in VRAM */
    int w, h;      /* visible size in pixels */
    int rgb24;     /* 24-bit mode (movies): 3 bytes per pixel in VRAM */
    int enabled;   /* SetDispMask(1) */
} PcDisplay;

extern uint16_t pc_vram[PC_VRAM_H][PC_VRAM_W];
extern PcDisplay pc_display;

/* Render check (debugging): what was drawn into the displayed area since
 * the last call. With double buffering the game never draws where the
 * picture is shown, so draws > 0 means a torn or half-drawn frame on
 * screen; loads are image uploads (movies write there on purpose). The
 * box is the union of the drawn areas, in VRAM coordinates. Resets the
 * counters. */
typedef struct {
    int draws, loads;
    int x0, y0, x1, y1;
} PcDisplayWrites;
void pc_gpu_take_display_writes(PcDisplayWrites* out);

void pc_gpu_reset(void);

/* The E1-E6 drawing state as an opaque block (the GL self-test). */
size_t pc_gpu_state_size(void);
void pc_gpu_state_get(void* out);
void pc_gpu_state_set(const void* in);

/* PS1 dithering (4x4 ordered pattern on shaded and colour-modulated
 * polygons). Off by default on the PC: magnified on a modern display it
 * shows as a dot grid. --dither turns it back on for the original look. */
extern int pc_gpu_dither_enabled;

/* Fast test mode (--fast): when set, triangles, lines and sprites update the
 * render check but write no pixels. Fills, uploads and copies still run.
 * platform.c turns it off around the frames that are dumped. */
extern int pc_gpu_skip_pixels;

/* Editor pixel pick: when not NULL (PC_VRAM_W * PC_VRAM_H entries, set by
 * the editor), each VRAM pixel written keeps what wrote it last: the
 * address of the drawing command's first word, or PC_GPU_PICK_FILL /
 * PC_GPU_PICK_LOAD (a fill, an image upload or copy). */
extern uintptr_t* pc_gpu_pick;
#define PC_GPU_PICK_FILL ((uintptr_t)1)
#define PC_GPU_PICK_LOAD ((uintptr_t)2)

/* Editor wireframe: when pc_gpu_wire_on, the edges of each polygon (kind
 * 0 flat, 1 textured) and sprite (kind 2) drawn are recorded; at each shown
 * frame pc_gpu_wire_frame keeps those inside the displayed area, which
 * pc_gpu_wire_edges returns (5 shorts an edge: x0, y0, x1, y1 in display
 * pixels, kind). */
extern int pc_gpu_wire_on;
void pc_gpu_wire_frame(void);
const int16_t* pc_gpu_wire_edges(int* count);

/* The game built its screen blur: the packets from..to (gpu_gl.c draws them as
 * one). */
void pc_gpu_blur(const void* from, const void* to);

/* Executes `words` 32-bit words of GP0 commands (one OT packet body). */
void pc_gpu_exec(const uint32_t* words, int count);

/* Walks an ordering table linked list starting at `packet` (a RAM pointer). */
void pc_gpu_draw_list(const uint32_t* packet);

/* VRAM transfers (rect in VRAM pixels, data packed as 16-bit pixels). */
void pc_gpu_load(int x, int y, int w, int h, const uint16_t* src);
void pc_gpu_store(int x, int y, int w, int h, uint16_t* dst);
void pc_gpu_move(int sx, int sy, int dx, int dy, int w, int h);
void pc_gpu_fill(int x, int y, int w, int h, uint32_t rgb24);

/* Converts the displayed area to 8-bit RGB (w*h*3 bytes, w/h from
 * pc_display). Returns 0 if the display is off or the buffer is too small. */
int pc_gpu_snapshot(uint8_t* rgb, int capacity, int* w, int* h);

/* Delivers the DrawSync callback after a list has been drawn. */
void pc_gpu_poll_callbacks(void);
