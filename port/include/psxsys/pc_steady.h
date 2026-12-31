/* --steady-textures: the corners of the 3D world's polygons at their exact
 * place, with their depth. The game projects corners to whole pixels and
 * hands only those to the GPU, so surfaces jitter and textures bend. Here
 * the GTE (gte.c) also keeps each projection's exact result, the game's
 * drawing code records it for the polygon it builds (steady.c), and the
 * OpenGL and Vulkan renderers draw with it. A polygon without a record, or
 * whose corners are no longer those recorded, is drawn as on the PS1. The
 * polygons themselves never change. */
#pragma once

#include <stdint.h>

typedef struct {
    uint32_t sxy; /* the GTE's own result, y << 16 | x */
    float x, y;   /* before rounding */
    float q;      /* the scale it was projected with, H / depth */
} PcSteady;

extern int pc_steady_on;

/* The last n (1-3) projected points, oldest first. */
void pc_steady_get(PcSteady* out, int n);

/* cmd: the polygon's first command word (colour and code). d NULL: 3 corners. */
void pc_steady_poly(const void* cmd, const PcSteady* a, const PcSteady* b, const PcSteady* c, const PcSteady* d);

/* The models (4B16C.c): points kept by vertex index, the corners of the face
 * being drawn, then its polygons, each corner found by its rounded place. */
void pc_steady_vertices(int first, int n);
void pc_steady_face(unsigned i0, unsigned i1, unsigned i2, unsigned i3);
void pc_steady_face_poly(const void* cmd, int n, uint32_t s0, uint32_t s1, uint32_t s2, uint32_t s3);

/* gpu.c: the corners recorded for the polygon at cmd; 0 if there are none
 * or its places (xy) are others. */
int pc_steady_find(const uint32_t* cmd, int n, const uint32_t* xy, PcSteady* out);
