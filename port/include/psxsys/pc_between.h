/* --in-between: a picture between every two of the game's. The game draws 30
 * a second and keeps doing so; only what the window shows changes. The next
 * picture is complete while the last one is still shown (the PS1's two
 * buffers), so the one between them costs no delay: its polygons are drawn
 * once more with their corners halfway.
 *
 * Where a corner was in the last picture is known from the matrix it was
 * projected with (pc_steady.h): each joint's and room object's matrix is kept
 * by its address, and the corner projected with the mean of the last one and
 * the new one. What has no such matrix is paired with the same command of the
 * last picture, or shown where it is. Nothing is put between two pictures
 * with a camera cut, nor an object that jumped. */
#pragma once

#include <stdint.h>

extern int pc_between_on;

/* A corner's place halfway: from: whose (0: not known). */
typedef struct {
    float x, y, q;
    uint32_t from;
} PcBetween;
#define PC_BETWEEN_ALWAYS 0x20000000u /* from: halfway whenever there is a picture between */

/* gte.c, steady.c: the matrix (a joint's or object's address; NULL: none)
 * projected with next; the camera's just built; the joints of one body, which
 * jump together. */
void pc_between_use(const void* m);
void pc_between_view(const void* m);
/* gte_lib.c, steady.c: the matrix set by an effect, which draws around points:
 * its own (it is kept as long as the effect) or the camera's. */
void pc_between_effect(const void* m);
void pc_between_group(const void* bones);
/* gte.c: m: view from v, 3 x 4, exact; the corner at v, projected to sxy. */
void pc_between_point(const int32_t* rotation, const int32_t* screen, int h, double zoom, double wide, const int32_t v[3],
    uint32_t sxy, PcBetween* out);

/* steady.c: a point of what is built around points, shown at sxy. */
void pc_between_point_at(uint32_t sxy, const PcBetween* at);

/* gpu.c: the corners of a command without records (x, y of the packet), n of
 * them, 1 for a rectangle. part: the HUD part it belongs to + 1, 0 none. key:
 * what it is drawn with. */
void pc_between_find(uint32_t key, int n, const int (*xy)[2], int part, PcBetween* out);

/* gpu_gl.c: 1 if the corner is shown halfway; dx, dy: and how much more. */
int pc_between_use_corner(uint32_t from, float* dx, float* dy);
/* window.c: a picture was shown; the tables move on. */
void pc_between_next(void);
void pc_between_forget(void);
/* Whether the drawn picture has the camera of the last one. */
int pc_between_follows(void);

/* gpu_gl.c: the picture at x, y (w x h) was drawn since the last call to
 * pc_gpu_gl_between_begin: draws it again halfway in the target (1), until
 * _end puts the real one back. whole: at its real places (QA). */
void pc_gpu_gl_between_begin(void);
int pc_gpu_gl_between(int x, int y, int w, int h, int whole);
void pc_gpu_gl_between_end(void);
/* 1: more was drawn in the picture since (a list over a menu): the one between
 * lacks it. */
int pc_gpu_gl_between_late(void);
