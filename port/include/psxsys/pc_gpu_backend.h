/* What the hardware renderer (gpu_gl.c) asks of a graphics API: OpenGL
 * (its own end) or Vulkan (gpu_vk.c). gpu_gl.c decides what to draw, in
 * what order and with which textures; a backend holds the images (the
 * native VRAM's copy, the scaled target, the copy of drawn areas read as
 * textures) and draws into them. Coordinates are VRAM pixels. */
#pragma once

#include <stdint.h>

typedef struct {
    float x, y;           /* VRAM pixels */
    float u, v;           /* texels */
    float r, g, b;        /* 0-255 */
    float q;              /* H / depth: see info */
    uint16_t page[4];     /* texture page x, y; CLUT x, y */
    uint16_t info[4];     /* textured (1, 2 hi-res, 3 replaced, 4 tinted), raw + 2 HUD
                          * + 4 drawn in perspective (q) + 16 a little nearer, depth, mask bit */
    uint16_t rep[4];      /* replaced: its upload's origin and size in texels; else the first and last
                          * texel (u, v, u, v) the primitive may show */
} PcGpuVert;

/* The most vertices of one draw. */
#define PC_GPU_BATCH_MAX (3 * 8192)

/* The state a batch of triangles is drawn with: blend (-1 opaque, 0-3 a
 * mode, 4 the screen blur), twoPass (a textured semi-transparent batch: its opaque texels,
 * then its translucent ones), texture window, drawing area. */
typedef struct {
    int blend, twoPass;
    int depth, depthClear;  /* PcGlPrim.depth; the first of its kind: forget the last picture's */
    int checkMask, setMask; /* E6: mask test, mask bit set by every pixel */
    int texWin[4];
    int clip[4];             /* x0, y0, x1, y1, inclusive */
    unsigned repTex, refPal; /* the batch's pack image and its palette (pc_texpack.h), 0 none yet */
} PcGpuBatch;

typedef struct {
    const char* name;
    int (*init)(int scale, int exact);
    /* The native VRAM's pixels into its copy, and from there into the target. */
    void (*upload)(int x, int y, int w, int h);
    void (*copy)(int x, int y, int w, int h);
    void (*draw)(const PcGpuBatch* b, const PcGpuVert* v, int count);
    void (*fill)(int x, int y, int w, int h, float r, float g, float b); /* 0-1 */
    /* The target's area [x0..x1] x [y0..y1], kept to be read as a texture. */
    void (*keep)(int x0, int y0, int x1, int y1);
    void (*move)(int sx, int sy, int dx, int dy, int w, int h);
    /* A texture pack's image; sharp: not filtered. 0 on failure. */
    unsigned (*texture)(const void* rgba, int pitch, int w, int h, int sharp);
    /* The target's area set aside, or put back. 0 on failure. */
    int (*stash)(int x, int y, int w, int h, int back);
    /* The target's pixels (x, y, w, h in its own pixels). */
    int (*read)(int x, int y, int w, int h, uint8_t* rgba);
} PcGpuBackend;

extern const PcGpuBackend* pc_gpu_backend; /* the one in use */
extern const PcGpuBackend pc_gpu_backend_gl;
extern const PcGpuBackend pc_gpu_backend_vk;
