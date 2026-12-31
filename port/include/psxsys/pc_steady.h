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

/* Models hang on joints, each placed from its parent's and cut to a whole
 * unit: the further down the chain, the further off. m: a joint's matrix,
 * whose translation is the GTE's last result, from parent's (NULL: from the
 * camera's). The cut part is kept by the matrix's address and used only while
 * its translation is the one recorded. */
void pc_steady_joint(const void* m, const void* parent);
/* m is a copy of the joint from. */
void pc_steady_joint_copy(const void* m, const void* from);
/* The joint of the points projected next; NULL: none. */
void pc_steady_joint_use(const void* m);

/* steady.c <-> gte.c: the last result (MAC1-3) with the part cut off (less
 * its average), and what to add to the points projected next. */
void pc_steady_last(int32_t t[3], float cut[3]);
extern float pc_steady_shift[3];

/* gpu.c: the corners recorded for the polygon at cmd; 0 if there are none
 * or its places (xy) are others. */
int pc_steady_find(const uint32_t* cmd, int n, const uint32_t* xy, PcSteady* out);
