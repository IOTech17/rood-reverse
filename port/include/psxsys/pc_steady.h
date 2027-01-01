/* --steady-textures: the corners of the 3D world's polygons at their exact
 * place, with their depth. The game projects corners to whole pixels and
 * hands only those to the GPU, so surfaces jitter and textures bend. Here
 * the GTE (gte.c) also keeps each projection's exact result, the game's
 * drawing code records it for the polygon it builds (steady.c), and the
 * OpenGL and Vulkan renderers draw with it. A polygon without a record, or
 * whose corners are no longer those recorded, is drawn as on the PS1. The
 * polygons themselves never change. */
#pragma once

#include "pc_between.h"

#include <stdint.h>

typedef struct {
    uint32_t sxy; /* the GTE's own result, y << 16 | x */
    float x, y;   /* before rounding */
    float q;      /* the scale it was projected with, H / depth */
    PcBetween mid; /* --in-between: halfway from the last picture */
} PcSteady;

extern int pc_steady_on;    /* kept: for --steady-textures or --in-between */
extern int pc_steady_shown; /* --steady-textures: drawn with */

/* The last n (1-3) projected points, oldest first. */
void pc_steady_get(PcSteady* out, int n);

/* cmd: the polygon's first command word (colour and code). d NULL: 3 corners. */
void pc_steady_poly(const void* cmd, const PcSteady* a, const PcSteady* b, const PcSteady* c, const PcSteady* d);
/* The same for a polygon of the room and its objects (2EA3C.c), which hide
 * each other by their depth: see pc_gpu_draw_list. */
void pc_steady_room_poly(const void* cmd, const PcSteady* a, const PcSteady* b, const PcSteady* c, const PcSteady* d);

/* Which side of a, b, c is seen: whole, their NormalClip, or with
 * --steady-textures its like at the exact corners. The polygon is drawn with
 * those: decided at the whole ones, what is seen almost from the side comes
 * and goes while it is still wide enough to notice. */
double pc_steady_side(const PcSteady* a, const PcSteady* b, const PcSteady* c, long whole);

/* The game draws far room polygons with half-size textures, one polygon at a
 * time: walls jump and blur as the camera passes. A texture filter does this
 * job at every distance: then the whole ones are used. */
int pc_steady_whole_textures(void);

/* The models (4B16C.c): points kept by vertex index, the corners of the face
 * being drawn, then its polygons, each corner found by its rounded place. */
void pc_steady_vertices(int first, int n);
void pc_steady_face(unsigned i0, unsigned i1, unsigned i2, unsigned i3);
/* pc_steady_side of its corners a, b, c, whose places are s0-s2. */
double pc_steady_clip(int a, int b, int c, uint32_t s0, uint32_t s1, uint32_t s2);
/* The same for the whole face, s0-s2 its first three: a bent one is seen when
 * either half is, as the game has it for rooms. By the first half alone, the
 * other goes in one blink while it is still wide. */
double pc_steady_front(uint32_t s0, uint32_t s1, uint32_t s2);
/* Its place in the drawing order, which the game takes from the rounded depth
 * of its corners (whole, a quarter of the mean): with --steady-textures from
 * the exact one, and the place of the last picture is kept until the depth is
 * clearly past it. Otherwise two surfaces that are about as far take turns in
 * front with each breath. polygon: in the model; corners: a bit for each. */
unsigned pc_steady_order(const void* polygon, int corners, unsigned whole);
/* The same for a polygon of its own, at its nearest corner. */
unsigned pc_steady_order_near(const void* polygon, const PcSteady* a, const PcSteady* b, const PcSteady* c, unsigned whole);
/* An effect's sprite, flat and turned around a point just projected from a
 * matrix m: _at keeps the point with the fraction (4096ths) the game drops, and
 * the place halfway from the last picture's, velocity before; _poly records
 * the textured quad w the game built around it, of the sprite's corners xy,
 * turned and sized by cosine and sine (4096ths) times zoom / (depth / 4). */
void pc_steady_sprite_at(const void* m, const int position[3], const int velocity[3]);
void pc_steady_sprite_poly(const uint32_t* w, const short xy[4][2], int cosine, int sine, int zoom);
/* A particle (rain, a leaf) just projected from now, which was at was in the
 * last picture: what is drawn at x, y moves with it (--in-between). */
void pc_steady_particle(const void* m, const short now[3], const short was[3], int x, int y);
/* One placed on the screen: at x, y now, dx, dy further than in the last picture. */
void pc_steady_dot(int x, int y, int dx, int dy);
/* (gte_lib.c) Records the polygon w of the last RotAverage4's points. */
void pc_steady_average4(const void* w);
/* (gte.c) How far it is, in the GTE's units. */
double pc_steady_depth(const PcSteady* p);
void pc_steady_face_poly(const void* cmd, int n, uint32_t s0, uint32_t s1, uint32_t s2, uint32_t s3);

/* Models hang on joints, each placed from its parent's and cut to a whole
 * unit: the further down the chain, the further off. m: a joint's matrix,
 * whose translation is the GTE's last result, from parent's (NULL: from the
 * camera's). The cut part is kept by the matrix's address and used only while
 * its translation is the one recorded. */
void pc_steady_joint(const void* m, const void* parent);
/* m placed a second time in a frame, a few units aside (the light edge scenes
 * give a character is a flat copy behind it): keeps the first one's cut, so
 * that the two stay as many whole units apart as on the PS1. */
void pc_steady_joint_again(const void* m);
/* The same as pc_steady_joint for a room object, which has no parent. */
void pc_steady_object(const void* m);
/* m is a copy of the joint from. */
void pc_steady_joint_copy(const void* m, const void* from);
/* An actor's body moves by its animation's track (half units), cut to whole
 * units before the joints hang on it: the whole actor shakes. Adds the part
 * cut from offset, the place used, to m's record, seen through camera.
 * angles: x, y, z (4096 = a turn); size and scale[3]: 4096 = 1; flat: not the
 * height (its shadow). Stretched unevenly, it stays on whole units. */
void pc_steady_root(const void* m, const void* camera, const short* position, const short* angles, const short* scale,
    const short* track, int size, const short* offset, int flat);
/* The pose itself is stored in coarse steps: angles of 1/8192 of a turn, of
 * which the drawing uses 1/4096, and a body height that waits and then jumps.
 * A character that only breathes trembles with them. Once a picture, before
 * the joints: follows the n joints' angles and the track smoothly, for the
 * drawing only, never more than 8 angle steps (0.35 degrees) or 2 half units
 * away; a real jump is taken at once. mode as func_800B28A8's: only 0 is a
 * new picture. */
void pc_steady_pose(const short* track, const short (*angles)[4], int n, int mode);
/* m, just placed, is parent's matrix (or camera's, for the first joint) turned
 * by angles, as func_800B17F0: kept without the GTE's rounding, from parent's
 * unrounded one, with bone's smooth angles (bone < 0: angles as they are, bit
 * 8: not its x). scale: 4096 = 1, NULL: none; size: the joint's own, 64 = 1. */
void pc_steady_joint_turn(const void* m, const void* parent, const short* angles, int bone, const short* scale,
    int whole, const short* size);
/* The joint of the points projected next; NULL: none. */
void pc_steady_joint_use(const void* m);

/* What the game rounded before that, used while the whole values are still the
 * ones given: a zoom's distance to the screen and a roll on their way in a
 * scene, and a camera at an angle and a distance from a point (at = from +
 * distance * direction; angles 4096 = a turn; distance < 0: looking from it). */
void pc_steady_zoom(int whole, double exact);
void pc_steady_roll(int whole, double exact);
void pc_steady_orbit(const int* at, const int* from, int yaw, int pitch, int distance);
/* A scene moves its camera's two ends (what it looks at, and the eye) along
 * lines and circles, cut to 1/4096 of the way and of a turn: at a distance of
 * 1300 the picture hops by two units. channel: the CameraChannel (4DEA8.c)
 * just stepped; first: the first step of its move; ease1-3: how far along,
 * unrounded. Works the same move out without rounding, from where the last
 * one really ended. Then the two places the camera is given, with the
 * channels' own and what they are attached to, or NULL. */
void pc_steady_channel(int eye, const void* channel, int first, double ease1, double ease2, double ease3,
    double easeMomentum);
void pc_steady_eyes(const int* lookAt, const int* lookAtChannel, const int* position, const int* positionChannel,
    const int* attached, int swaying);
/* A sway or shake of both (ShakeEntry), which the game cuts to whole units:
 * its flags and unrounded offset; -1 before the first of a picture. */
void pc_steady_sway(int flags, double offset);
/* The game rounds the camera's place and direction to whole units and its
 * view to 1/4096. m: the view just built from position and lookAt (world
 * units * 4096), roll (4096 = a turn) and scale (4096 = 1), as
 * vs_battle_updateViewMatrix does. All exact corners are then moved from
 * that view to the unrounded one, by the same small turn and shift. */
void pc_steady_view(const void* m, const int* position, const int* lookAt, int roll, int scale);
/* The cloudy sky is a picture that slides a pixel for each 4096th of a turn.
 * scroll: x, y, the place the game rounded, from its angles (yaw, pitch), the
 * pixels in a turn and an offset; then each tile's polygon, at x, y before
 * the roll. */
void pc_steady_sky_scroll(int x, int y, int yaw, int pitch, int turnX, int turnY, int offsetX, int offsetY);
void pc_steady_sky(const void* cmd, const short xy[4][2], int x, int y, int roll);
extern float pc_steady_turn[3][3], pc_steady_move[3];
extern int pc_steady_zoom_whole;
extern double pc_steady_zoom_exact;

/* steady.c <-> gte.c: the last result (MAC1-3) with the part cut off,
 * and of what point; what to add to the points projected next and to the
 * matrix they are turned with. */
void pc_steady_last(int32_t t[3], float cut[3], float v[3]);
extern float pc_steady_shift[3], pc_steady_bend[3][3];

/* gpu.c: the corners recorded for the polygon at cmd; 0 if there are none
 * or its places (xy) are others. */
int pc_steady_find(const uint32_t* cmd, int n, const uint32_t* xy, PcSteady* out);
