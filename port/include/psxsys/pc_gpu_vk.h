/* Vulkan end of the hardware renderer (port/src/gpu_vk.c, --vulkan). It
 * draws with the Vulkan device of SDL's renderer, which shows its picture
 * (and the editor) as it shows the software GPU's. */
#pragma once

#include <SDL3/SDL.h>

/* The device to draw with, before pc_gpu_gl_init; 0: not a Vulkan one. */
int pc_gpu_vk_device(SDL_Renderer* renderer);
/* The target's rectangle (its own pixels) as a texture, for a window area
 * of outW x outH: a larger picture is averaged down by whole factors. The
 * texture stays the renderer's. NULL when Vulkan failed (logged once; the
 * hardware renderer is then off). */
SDL_Texture* pc_gpu_vk_picture(int x, int y, int w, int h, int outW, int outH, int which);
/* The most samples per pixel and the largest image, and the device's name. */
void pc_gpu_vk_limits(int* samples, int* size, char* name, int nameSize);
/* Before SDL's renderer is destroyed. */
void pc_gpu_vk_close(void);
