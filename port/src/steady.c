/* --steady-textures: see pc_steady.h. All of it is the host's: a save state
 * neither holds it nor needs it (polygons built before a load are drawn as
 * on the PS1, for one frame). */
#include "pc_gpu_gl.h"
#include "pc_gte.h"
#include "pc_platform.h"
#include "pc_steady.h"

#include "psx_types.h"
#include <libgte.h>

#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

PC_HOST int pc_steady_on, pc_steady_shown;

typedef struct {
    uint32_t cmd; /* the polygon's address */
    int n, room;
    PcSteady v[4];
} Record;

/* By address: the game builds polygons one after another in two buffers. */
#define RECORDS 65536
#define VERTICES 0x300 /* D_800F2458_t.vertexSxy */

static PC_HOST Record* records;
static PC_HOST PcSteady vertices[VERTICES];
static PC_HOST PcSteady face[4];

void pc_steady_poly(const void* cmd, const PcSteady* a, const PcSteady* b, const PcSteady* c, const PcSteady* d)
{
    uint32_t at = (uint32_t)(uintptr_t)cmd;
    Record* r;
    if (!pc_steady_on || (records == NULL && (records = calloc(RECORDS, sizeof *records)) == NULL)) {
        return;
    }
    r = &records[at / 4 % RECORDS];
    r->cmd = at;
    r->n = d != NULL ? 4 : 3;
    r->room = 0;
    r->v[0] = *a;
    r->v[1] = *b;
    r->v[2] = *c;
    if (d != NULL) {
        r->v[3] = *d;
    }
}

void pc_steady_room_poly(const void* cmd, const PcSteady* a, const PcSteady* b, const PcSteady* c, const PcSteady* d)
{
    pc_steady_poly(cmd, a, b, c, d);
    if (records != NULL) {
        records[(uint32_t)(uintptr_t)cmd / 4 % RECORDS].room = 1;
    }
}

int pc_steady_whole_textures(void)
{
    return pc_steady_shown && pc_gpu_gl_on && pc_gpu_gl_filter != 0;
}

void pc_steady_vertices(int first, int n)
{
    if (pc_steady_on && first >= 0 && first + n <= VERTICES) {
        pc_steady_get(&vertices[first], n);
    }
}

void pc_steady_face(unsigned i0, unsigned i1, unsigned i2, unsigned i3)
{
    if (pc_steady_on && i0 < VERTICES && i1 < VERTICES && i2 < VERTICES && i3 < VERTICES) {
        face[0] = vertices[i0];
        face[1] = vertices[i1];
        face[2] = vertices[i2];
        face[3] = vertices[i3];
    }
}

/* The GTE keeps places within -1024 to 1023: beyond, the two differ widely. */
static int held(uint32_t sxy)
{
    short x = (short)sxy, y = (short)(sxy >> 16);
    return x <= -0x400 || x >= 0x3FF || y <= -0x400 || y >= 0x3FF;
}

double pc_steady_side(const PcSteady* a, const PcSteady* b, const PcSteady* c, long whole)
{
    if (!pc_steady_shown || held(a->sxy) || held(b->sxy) || held(c->sxy)) {
        return whole;
    }
    return ((double)b->x - a->x) * ((double)c->y - a->y) - ((double)c->x - a->x) * ((double)b->y - a->y);
}

double pc_steady_clip(int a, int b, int c, uint32_t s0, uint32_t s1, uint32_t s2)
{
    long whole = NormalClip(s0, s1, s2);
    if (face[a].sxy != s0 || face[b].sxy != s1 || face[c].sxy != s2) {
        return whole;
    }
    return pc_steady_side(&face[a], &face[b], &face[c], whole);
}

double pc_steady_front(uint32_t s0, uint32_t s1, uint32_t s2)
{
    double first = pc_steady_clip(0, 1, 2, s0, s1, s2);
    return first > 0 || !pc_steady_shown ? first : fmax(first, pc_steady_side(&face[1], &face[3], &face[2], -1));
}

/* Places in the drawing order, by model polygon and who has it. */
#define ORDERS 16384
typedef struct {
    uint32_t polygon, who;
    int place;
    long seen; /* the picture */
} Order;

static PC_HOST Order* orders;
static PC_HOST uint32_t orderOf; /* who is being drawn */

static unsigned order(const void* polygon, double depth, unsigned whole)
{
    uint32_t at = (uint32_t)(uintptr_t)polygon;
    long now = pc_frames_shown();
    double exact = depth / 4.0;
    Order* o;
    if ((orders == NULL && (orders = calloc(ORDERS, sizeof *orders)) == NULL) || !(fabs(exact - whole) < 3.0)) {
        return whole;
    }
    o = &orders[(at * 31 + orderOf / 4 * 17) % ORDERS];
    if (o->polygon != at || o->who != orderOf || now - o->seen > 8 || now < o->seen || exact < o->place - 0.5
        || exact >= o->place + 1.5) {
        o->place = (int)exact;
    }
    o->polygon = at;
    o->who = orderOf;
    o->seen = now;
    return (unsigned)o->place;
}

unsigned pc_steady_order(const void* polygon, int corners, unsigned whole)
{
    double sum = 0;
    int i, n = 0;
    if (!pc_steady_shown) {
        return whole;
    }
    for (i = 0; i < 4; ++i) {
        if (corners >> i & 1) {
            sum += pc_steady_depth(&face[i]);
            ++n;
        }
    }
    /* the halves of a split one apart */
    return order((const char*)polygon + (corners == 15 ? 0 : corners & 3), sum / n, whole);
}

unsigned pc_steady_order_near(const void* polygon, const PcSteady* a, const PcSteady* b, const PcSteady* c, unsigned whole)
{
    return pc_steady_shown ? order(polygon, fmin(fmin(pc_steady_depth(a), pc_steady_depth(b)), pc_steady_depth(c)), whole)
                           : whole;
}

void pc_steady_face_poly(const void* cmd, int n, uint32_t s0, uint32_t s1, uint32_t s2, uint32_t s3)
{
    uint32_t s[4] = { s0, s1, s2, s3 };
    const PcSteady* v[4] = { NULL };
    int i, k;
    if (!pc_steady_on) {
        return;
    }
    for (i = 0; i < n; ++i) {
        for (k = 0; k < 4 && face[(i + k) & 3].sxy != s[i]; ++k) {
        }
        if (k == 4) {
            return;
        }
        v[i] = &face[(i + k) & 3];
    }
    pc_steady_poly(cmd, v[0], v[1], v[2], v[3]);
}

static PC_HOST PcSteady spriteAt;
static PC_HOST float spriteMid[2]; /* --in-between: halfway from it */

/* The point just projected, moved by v (4096ths); the registers stay the same. */
static void sprite_moved(const MATRIX* view, const double v[3], PcSteady* out)
{
    float shift[3];
    int i;
    memcpy(shift, pc_steady_shift, sizeof shift);
    for (i = 0; i < 3; ++i) {
        pc_steady_shift[i] += (float)((view->m[i][0] * v[0] + view->m[i][1] * v[1] + view->m[i][2] * v[2])
            / (4096.0 * 4096.0));
    }
    pc_gte_rtps(1, 0);
    pc_steady_get(out, 1);
    memcpy(pc_steady_shift, shift, sizeof shift);
}

void pc_steady_sprite_at(const void* m, const int position[3], const int velocity[3])
{
    double now[3], before[3];
    PcSteady whole, halfway;
    int i;
    if (!pc_steady_on) {
        return;
    }
    if (pc_between_on) {
        pc_between_effect(m);
        pc_gte_rtps(1, 0);
    }
    pc_steady_get(&whole, 1);
    for (i = 0; i < 3; ++i) {
        now[i] = position[i] & 0xFFF;
        before[i] = now[i] - velocity[i] * 0.5;
    }
    sprite_moved(m, before, &halfway);
    sprite_moved(m, now, &spriteAt);
    spriteAt.mid = whole.mid;
    spriteMid[0] = whole.mid.x - whole.x + halfway.x - spriteAt.x;
    spriteMid[1] = whole.mid.y - whole.y + halfway.y - spriteAt.y;
}

void pc_steady_particle(const void* m, const short now[3], const short was[3], int x, int y)
{
    const double back[3] = { (was[0] - now[0]) * 2048.0, (was[1] - now[1]) * 2048.0, (was[2] - now[2]) * 2048.0 };
    PcSteady whole, halfway;
    PcBetween mid;
    if (!pc_steady_on || !pc_between_on) {
        return;
    }
    pc_steady_get(&whole, 1);
    sprite_moved(m, back, &halfway);
    mid = whole.mid;
    mid.x += halfway.x - whole.x + (float)(x - (short)whole.sxy);
    mid.y += halfway.y - whole.y + (float)(y - (short)(whole.sxy >> 16));
    pc_between_point_at((uint32_t)(uint16_t)y << 16 | (uint16_t)x, &mid);
}

void pc_steady_dot(int x, int y, int dx, int dy)
{
    PcBetween mid = { (float)x - (float)dx * 0.5f, (float)y - (float)dy * 0.5f, 1.0f, PC_BETWEEN_ALWAYS };
    if (!pc_steady_on || !pc_between_on) {
        return;
    }
    if (abs(dx) > 64 || abs(dy) > 64) { /* come back at the other side */
        mid.x = (float)x;
        mid.y = (float)y;
    }
    pc_between_point_at((uint32_t)(uint16_t)y << 16 | (uint16_t)x, &mid);
}

void pc_steady_sprite_poly(const uint32_t* w, const short xy[4][2], int cosine, int sine, int zoom)
{
    double size;
    PcSteady v[4];
    int i;
    if (!pc_steady_on) {
        return;
    }
    size = zoom / (pc_steady_depth(&spriteAt) / 4.0) / 4096.0 / 4096.0;
    for (i = 0; i < 4; ++i) {
        uint32_t sxy = w[1 + 2 * i];
        v[i] = spriteAt;
        v[i].sxy = sxy;
        v[i].x += (float)((xy[i][0] * (double)cosine - xy[i][1] * (double)sine) * size);
        v[i].y += (float)((xy[i][0] * (double)sine + xy[i][1] * (double)cosine) * size);
        if (held(sxy) || fabs(v[i].x - (short)sxy) > 16.0 || fabs(v[i].y - (short)(sxy >> 16)) > 16.0) {
            return;
        }
        v[i].mid.x = v[i].x + spriteMid[0];
        v[i].mid.y = v[i].y + spriteMid[1];
    }
    pc_steady_poly(w, &v[0], &v[1], &v[2], &v[3]);
}

int pc_steady_find(const uint32_t* cmd, int n, const uint32_t* xy, PcSteady* out)
{
    uint32_t at = (uint32_t)(uintptr_t)cmd;
    const Record* r;
    int i;
    if (records == NULL) {
        return 0;
    }
    r = &records[at / 4 % RECORDS];
    if (r->cmd != at || r->n != n) {
        return 0;
    }
    for (i = 0; i < n; ++i) {
        if (r->v[i].sxy != xy[i]) {
            return 0;
        }
    }
    memcpy(out, r->v, (size_t)n * sizeof *out);
    /* One beside or behind the eye is no surface any more: its corners are
     * where the GTE gave up (H / depth at 2), before all that is seen. */
    for (i = 0; i < n && r->room; ++i) {
        if (!(r->v[i].q > 0 && r->v[i].q < 1.99f) || held(r->v[i].sxy)) {
            return 1;
        }
    }
    return r->room ? 2 : 1;
}

typedef struct {
    uint32_t at; /* the matrix's address */
    int32_t t[3];
    float cut[3];
    int turned;        /* the rest is known */
    float bend[3][3];  /* what the GTE's rounding took from the matrix */
    float exact[3][3]; /* the unrounded matrix, before the joint's own scale */
} Joint;

#define JOINTS 65536 /* by address / 32, a MATRIX: the PS1's 2 MB */

#define JOINTS_OF_ONE 41 /* D_800F4538_unkC54.unk0 */

static PC_HOST Joint* joints;

static Joint* joint(const void* m)
{
    return &joints[(uint32_t)(uintptr_t)m / 32 % JOINTS];
}

/* m's record, or NULL if its translation is no longer that one. */
static const Joint* joint_find(const void* m)
{
    const Joint* j;
    if (m == NULL || joints == NULL) {
        return NULL;
    }
    j = joint(m);
    return j->at == (uint32_t)(uintptr_t)m && memcmp(j->t, ((const MATRIX*)m)->t, sizeof j->t) == 0 ? j : NULL;
}

static void record(const void* m, const void* parent, float average)
{
    const Joint* from;
    Joint j;
    float v[3];
    int i;
    if (!pc_steady_on || (joints == NULL && (joints = calloc(JOINTS, sizeof *joints)) == NULL)) {
        return;
    }
    from = joint_find(parent);
    memset(&j, 0, sizeof j);
    j.at = (uint32_t)(uintptr_t)m;
    pc_steady_last(j.t, j.cut, v);
    for (i = 0; i < 3; ++i) {
        if (j.cut[i] != 0.0f) { /* 0: nothing to cut, so no average either */
            j.cut[i] -= average;
        }
        if (from != NULL) {
            j.cut[i] += from->cut[i] + from->bend[i][0] * v[0] + from->bend[i][1] * v[1] + from->bend[i][2] * v[2];
        }
    }
    *joint(m) = j;
}

/* >> cuts half a unit on average: that much stays, the scenes are staged
 * with it. */
void pc_steady_joint(const void* m, const void* parent)
{
    record(m, parent, 0.5f);
}

void pc_steady_joint_again(const void* m)
{
    float cut[3], v[3];
    if (pc_steady_on && joints != NULL && joint(m)->at == (uint32_t)(uintptr_t)m) {
        pc_steady_last(joint(m)->t, cut, v);
    }
}

void pc_steady_object(const void* m)
{
    record(m, NULL, 0.0f);
}

/* A stored value and where the drawing has it. */
typedef struct {
    double at, speed;
    int whole;
} Follow;

typedef struct {
    const short* track; /* whose: the actor's track */
    int n;
    Follow angles[JOINTS_OF_ONE][3], tracks[3];
} Pose;

#define POSES 17 /* D_800F4538 */

static PC_HOST Pose* poses;
static PC_HOST int nextPose;
static PC_HOST const Pose* pose; /* of the joints being placed */

static Pose* pose_find(const short* track)
{
    int i;
    for (i = 0; poses != NULL && i < POSES; ++i) {
        if (poses[i].track == track) {
            return &poses[i];
        }
    }
    return NULL;
}

/* A constant-speed tracker, held within most of the stored value. */
static void follow(Follow* f, int whole, int turn, double most, int start)
{
    double ahead = f->at + f->speed, off = whole - ahead;
    if (turn != 0) {
        off = remainder(off, turn);
    }
    if (start || fabs(off) > 8.0 * most) {
        f->at = whole;
        f->speed = 0;
    } else {
        ahead += 0.35 * off;
        f->speed += 0.35 * 0.35 / (2.0 - 0.35) * off;
        off = whole - ahead;
        if (turn != 0) {
            off = remainder(off, turn);
        }
        f->at = whole - (off > most ? most : off < -most ? -most : off);
    }
    f->whole = whole;
}

void pc_steady_pose(const short* track, const short (*angles)[4], int n, int mode)
{
    Pose* p;
    int start = 0, i, k;
    if (!pc_steady_on || mode >= 2 || n > JOINTS_OF_ONE
        || (poses == NULL && (poses = calloc(POSES, sizeof *poses)) == NULL)) {
        pose = NULL; /* another pose than the actor's own */
        return;
    }
    p = pose_find(track);
    if (p == NULL) {
        p = &poses[nextPose];
        nextPose = (nextPose + 1) % POSES;
        p->track = track;
        start = 1;
    }
    pose = p;
    if (mode != 0 && !start) {
        return;
    }
    start |= p->n != n;
    p->n = n;
    for (i = 0; i < 3; ++i) {
        follow(&p->tracks[i], track[i], 0, 2.0, start);
        for (k = 0; k < n; ++k) {
            follow(&p->angles[k][i], angles[k][i], 8192, 8.0, start);
        }
    }
}

void pc_steady_joint_turn(const void* m, const void* parent, const short* angles, int bone, const short* scale,
    int whole, const short* size)
{
    const Joint* from = joint_find(parent);
    const MATRIX *used = m, *over = parent;
    double s[3], c[3], turn[3][3], exact[3][3];
    int i, j, k;
    Joint* o;
    if (!pc_steady_on || joint_find(m) == NULL) {
        return;
    }
    for (i = 0; i < 3; ++i) {
        double a = angles[i];
        if (pose != NULL && bone >= 0 && (bone & 0xFF) < pose->n && !(i == 0 && (bone & 0x100))) {
            const Follow* f = &pose->angles[bone & 0xFF][i];
            a += f->at / 2.0 - (f->whole >> 1);
        }
        s[i] = sin(a * 3.14159265358979 / 2048.0);
        c[i] = cos(a * 3.14159265358979 / 2048.0);
    }
    turn[0][0] = c[2] * c[1];
    turn[0][1] = s[1] * c[2] * s[0] - s[2] * c[0];
    turn[0][2] = s[1] * c[2] * c[0] + s[2] * s[0];
    turn[1][0] = s[2] * c[1];
    turn[1][1] = s[1] * s[2] * s[0] + c[2] * c[0];
    turn[1][2] = s[1] * s[2] * c[0] - c[2] * s[0];
    turn[2][0] = -s[1];
    turn[2][1] = c[1] * s[0];
    turn[2][2] = c[1] * c[0];
    for (i = 0; i < 3; ++i) {
        for (j = 0; j < 3; ++j) {
            exact[i][j] = 0;
            for (k = 0; k < 3; ++k) {
                exact[i][j] += (from != NULL && from->turned ? from->exact[i][k] : over->m[i][k] / 4096.0) * turn[k][j];
            }
            exact[i][j] *= whole / 4096.0 * (scale != NULL ? scale[j] / 4096.0 : 1.0);
        }
    }
    o = joint(m);
    for (i = 0; i < 3; ++i) {
        for (j = 0; j < 3; ++j) {
            o->exact[i][j] = (float)exact[i][j];
            o->bend[i][j] = (float)(exact[i][j] * size[j] / 64.0 - used->m[i][j] / 4096.0);
            if (!(fabsf(o->bend[i][j]) < 0.08f)) {
                memset(o->bend, 0, sizeof o->bend); /* turned by something else */
                return;
            }
        }
    }
    o->turned = 1;
}

void pc_steady_root(const void* m, const void* camera, const short* position, const short* angles, const short* scale,
    const short* track, int size, const short* offset, int flat)
{
    const MATRIX* view = camera;
    const Pose* smooth = pose_find(track);
    double s[3], c[3], v[3], at[3], part[3];
    int i;
    orderOf = (uint32_t)(uintptr_t)position;
    if (joint_find(m) == NULL || !pc_steady_on || scale[0] != scale[1] || scale[0] != scale[2]) {
        return;
    }
    for (i = 0; i < 3; ++i) {
        s[i] = sin(angles[i] * 3.14159265358979 / 2048.0);
        c[i] = cos(angles[i] * 3.14159265358979 / 2048.0);
        v[i] = (smooth != NULL ? smooth->tracks[i].at : track[i]) * scale[0] / 8192.0 * size / 4096.0;
    }
    /* as RotMatrixYXZ: z first, then x, then y */
    at[0] = c[2] * v[0] - s[2] * v[1];
    at[1] = s[2] * v[0] + c[2] * v[1];
    at[2] = s[0] * at[1] + c[0] * v[2];
    at[1] = c[0] * at[1] - s[0] * v[2];
    part[0] = position[0] + c[1] * at[0] + s[1] * at[2] - offset[0];
    part[1] = flat ? 0.0 : position[1] + at[1] - offset[1];
    part[2] = position[2] - s[1] * at[0] + c[1] * at[2] - offset[2];
    for (i = 0; i < 3; ++i) {
        if (!(fabs(part[i]) < 4.5)) {
            return; /* placed by something else */
        }
    }
    for (i = 0; i < 3; ++i) {
        joint(m)->cut[i] += (float)((view->m[i][0] * part[0] + view->m[i][1] * part[1] + view->m[i][2] * part[2]) / 4096.0);
    }
}

void pc_steady_joint_copy(const void* m, const void* from)
{
    const Joint* j = pc_steady_on ? joint_find(from) : NULL;
    if (j != NULL) {
        Joint copy = *j;
        copy.at = (uint32_t)(uintptr_t)m;
        if (memcmp(((const MATRIX*)m)->m, ((const MATRIX*)from)->m, sizeof ((const MATRIX*)m)->m) != 0) {
            copy.turned = 0; /* scaled */
            memset(copy.bend, 0, sizeof copy.bend);
        }
        *joint(m) = copy;
    }
}

void pc_steady_joint_use(const void* m)
{
    const Joint* j = pc_steady_on ? joint_find(m) : NULL;
    pc_between_use(m);
    if (j != NULL) {
        memcpy(pc_steady_shift, j->cut, sizeof pc_steady_shift);
        memcpy(pc_steady_bend, j->bend, sizeof pc_steady_bend);
    } else {
        memset(pc_steady_shift, 0, sizeof pc_steady_shift);
        memset(pc_steady_bend, 0, sizeof pc_steady_bend);
    }
}

PC_HOST float pc_steady_turn[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } }, pc_steady_move[3];

static void cross(const double a[3], const double b[3], double out[3])
{
    double length;
    int i;
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
    length = sqrt(out[0] * out[0] + out[1] * out[1] + out[2] * out[2]);
    for (i = 0; i < 3; ++i) {
        out[i] /= length;
    }
}

PC_HOST int pc_steady_zoom_whole;
PC_HOST double pc_steady_zoom_exact;
/* A place as the game has it and as it should be. */
typedef struct {
    int32_t whole[3];
    double at[3];
} Place;

static PC_HOST Place eyes[2]; /* of a scene: what it looks at, where from */
static PC_HOST int rollWhole, orbitAt[3], orbitFrom[3];
static PC_HOST double rollExact, orbitWay[3];

void pc_steady_zoom(int whole, double exact)
{
    pc_steady_zoom_whole = whole;
    pc_steady_zoom_exact = exact;
}

void pc_steady_roll(int whole, double exact)
{
    rollWhole = whole;
    rollExact = exact;
}

void pc_steady_orbit(const int* at, const int* from, int yaw, int pitch, int distance)
{
    double y = yaw * 3.14159265358979 / 2048.0, p = pitch * 3.14159265358979 / 2048.0;
    memcpy(orbitAt, at, sizeof orbitAt);
    memcpy(orbitFrom, from, sizeof orbitFrom);
    orbitWay[0] = sin(y) * cos(p);
    orbitWay[1] = sin(p);
    orbitWay[2] = cos(y) * cos(p);
    for (int i = 0; distance < 0 && i < 3; ++i) {
        orbitWay[i] = -orbitWay[i];
    }
}

static double exact_roll(int roll)
{
    return (roll == rollWhole ? rollExact : roll) * 3.14159265358979 / 2048.0;
}

/* at, turned to the exact direction if the game rounded it from its angles.
 * The distance stays: VectorNormal's is up to 0.3 % longer than asked. */
static void orbit(const int* at, const int* from, double out[3])
{
    int known = memcmp(at, orbitAt, sizeof orbitAt) == 0 && memcmp(from, orbitFrom, sizeof orbitFrom) == 0, i;
    double to[3], length, along = 0;
    for (i = 0; i < 3; ++i) {
        out[i] = at[i];
        to[i] = (double)at[i] - from[i];
        along += to[i] * orbitWay[i];
    }
    for (i = 0; i < 2; ++i) {
        if (memcmp(at, eyes[i].whole, sizeof eyes[i].whole) == 0) {
            memcpy(out, eyes[i].at, sizeof eyes[i].at);
            return;
        }
    }
    length = sqrt(to[0] * to[0] + to[1] * to[1] + to[2] * to[2]);
    for (i = 0; known && along > length * 0.9999 && i < 3; ++i) {
        out[i] = from[i] + orbitWay[i] * length;
    }
}

/* As CameraChannel (4DEA8.c); a unit is 4096. */
typedef struct {
    uint8_t mode, ease[3], time, duration, carryMomentum, carrying;
    int32_t value, delta;
    int16_t angle, angleDelta;
    int32_t start[4], position[4], velocity[4], aux[4], momentumStep[4], momentumPosition[4], previous[4], computed[4],
        current[4], other[4];
} Channel;

typedef struct {
    Place now, before;                         /* this step's and the last one's */
    double from[3], center[3], momentum[3], step[3]; /* of the move */
    int32_t move[13]; /* which: a loaded state may be in the middle of another */
} Track;

static PC_HOST Track track[2];

static void place(const Track* t, const int32_t* whole, double out[3])
{
    const Place* p = memcmp(whole, t->now.whole, sizeof t->now.whole) == 0 ? &t->now
                   : memcmp(whole, t->before.whole, sizeof t->before.whole) == 0 ? &t->before : NULL;
    int i;
    for (i = 0; i < 3; ++i) {
        out[i] = p != NULL ? p->at[i] : whole[i];
    }
}

void pc_steady_channel(int eye, const void* channel, int first, double ease1, double ease2, double ease3,
    double easeMomentum)
{
    const Channel* c = channel;
    Track* t = &track[eye != 0];
    double at[3], other[3], turn, angle, r0, r, limit = 8.0 * 4096.0;
    int32_t move[13] = { c->mode, c->duration, c->value, c->delta };
    int i;
    if (!pc_steady_on) {
        return;
    }
    for (i = 0; i < 3; ++i) {
        move[4 + i] = c->start[i];
        move[7 + i] = c->position[i];
        move[10 + i] = c->velocity[i];
    }
    place(&track[eye == 0], c->other, other);
    if (first) {
        place(t, c->previous, t->from);
        memcpy(t->move, move, sizeof move);
        /* 4: around where the other end was; 5: the same */
        place(&track[eye == 0], c->mode == 4 ? c->start : c->mode == 5 ? c->position : c->other, t->center);
    }
    for (i = 0; i < 3; ++i) {
        at[i] = c->computed[i];
    }
    switch (c->mode) {
    case 2: /* a line */
        for (i = 0; i < 3; ++i) {
            at[i] = t->from[i] + (c->position[i] - t->from[i]) * ease1;
        }
        break;
    case 3: /* an arc around the other end, which may move */
        r = r0 = angle = 0;
        for (i = 0; i < 3; ++i) {
            at[i] = t->from[i] + (c->position[i] - t->from[i]) * ease1 - other[i];
            angle += at[i] * at[i];
            r0 += (t->from[i] - t->center[i]) * (t->from[i] - t->center[i]);
            r += (c->position[i] - other[i]) * (c->position[i] - other[i]);
        }
        r = sqrt(r0) + (sqrt(r) - sqrt(r0)) * ease1;
        for (i = 0; i < 3; ++i) {
            at[i] = angle > 0 ? other[i] + at[i] / sqrt(angle) * r : c->computed[i];
        }
        break;
    case 4: /* a circle to a place */
    case 5: /* a circle by an angle */
        turn = c->angleDelta * 3.14159265358979 / 2048.0;
        angle = c->angle * 3.14159265358979 / 2048.0;
        r0 = hypot(t->from[0] - t->center[0], t->from[2] - t->center[2]);
        if (r0 > 4096.0) {
            angle = atan2(t->from[0] - t->center[0], t->from[2] - t->center[2]);
        }
        if (c->mode == 4) {
            double x = c->position[0] - t->center[0], z = c->position[2] - t->center[2];
            r = hypot(x, z) - r0;
            if (r + r0 > 4096.0) {
                turn += remainder(atan2(x, z) - angle - turn, 2.0 * 3.14159265358979);
            }
            at[1] = c->position[1];
        } else {
            r = c->value != 0 ? r0 * c->delta / c->value : 0;
            at[1] = (double)c->start[1] + c->velocity[1];
        }
        at[1] = t->from[1] + (at[1] - t->from[1]) * ease3;
        angle += turn * ease1;
        r = r0 + r * ease2;
        at[0] = t->center[0] + r * sin(angle);
        at[2] = t->center[2] + r * cos(angle);
        limit += r * 3.14159265358979 / 512.0; /* 4 steps */
        break;
    case 9: /* beside the other end */
        for (i = 0; i < 3; ++i) {
            at[i] = other[i] + t->from[i] - t->center[i];
        }
        break;
    }
    t->before = t->now;
    for (i = 0; i < 3; ++i) {
        if (c->carryMomentum & c->carrying) {
            t->momentum[i] += t->step[i];
            at[i] = t->momentum[i] + (at[i] - t->momentum[i]) * easeMomentum;
        }
        t->now.whole[i] = c->current[i];
        t->now.at[i] = at[i];
    }
    for (i = 0; i < 3; ++i) {
        if (memcmp(t->move, move, sizeof move) != 0 || !(fabs(at[i] - c->current[i]) < limit)) {
            for (i = 0; i < 3; ++i) {
                t->now.at[i] = c->current[i]; /* moved by something else */
            }
        }
    }
    if (c->time == c->duration) {
        place(t, c->previous, other);
        for (i = 0; i < 3; ++i) {
            t->momentum[i] = t->now.at[i];
            t->step[i] = t->now.at[i] - other[i];
        }
    }
}

static PC_HOST double sway[2][3];

void pc_steady_sway(int flags, double offset)
{
    int i, k;
    if (flags < 0) {
        memset(sway, 0, sizeof sway);
        return;
    }
    for (k = 0; k < 2; ++k) {
        for (i = 0; i < 3 && (flags >> k & 1); ++i) {
            sway[k][i] += offset * 4096.0 * ((flags >> (2 + 2 * i) & 3) - 1);
        }
    }
}

void pc_steady_eyes(const int* lookAt, const int* lookAtChannel, const int* position, const int* positionChannel,
    const int* attached, int swaying)
{
    const int32_t* given[2] = { lookAt, position };
    const int32_t* own[2] = { lookAtChannel, positionChannel };
    double heading;
    int i, k;
    for (k = 0; k < 2; ++k) {
        place(&track[k], own[k], eyes[k].at);
    }
    heading = atan2(eyes[0].at[0] - eyes[1].at[0], eyes[0].at[2] - eyes[1].at[2]);
    for (k = 0; k < 2; ++k) {
        double s = sin(heading), c = cos(heading);
        double by[3] = { sway[k][0] * c + sway[k][2] * s, sway[k][1], sway[k][2] * c - sway[k][0] * s };
        for (i = 0; i < 3; ++i) {
            double whole = (double)given[k][i] - own[k][i], fixed = attached != NULL ? attached[i] : 0;
            eyes[k].whole[i] = given[k][i];
            eyes[k].at[i] += swaying && fabs(fixed + by[i] - whole) < 6.0 * 4096.0 ? fixed + by[i] : whole;
        }
    }
}

static PC_HOST double sky[2], lookYaw, lookPitch;
static PC_HOST double skyAt[2], skyStep[2]; /* --in-between: the scroll, and from the last picture's */

void pc_steady_sky_scroll(int x, int y, int yaw, int pitch, int turnX, int turnY, int offsetX, int offsetY)
{
    double left = remainder(lookYaw - yaw, 4096.0), up = remainder(lookPitch - pitch, 4096.0);
    if (!(fabs(left) < 2.0 && fabs(up) < 2.0)) {
        left = up = 0; /* the sky's own angles */
    }
    sky[0] = (yaw + left) * turnX / 4096.0 - offsetX - x;
    sky[1] = offsetY - (pitch + up) * turnY / 4096.0 - y;
    skyStep[0] = remainder((yaw + left) * turnX / 4096.0 - skyAt[0], turnX);
    skyStep[1] = -((pitch + up) * turnY / 4096.0 - skyAt[1]);
    skyAt[0] += skyStep[0];
    skyAt[1] -= skyStep[1];
}

void pc_steady_sky(const void* cmd, const short xy[4][2], int x, int y, int roll)
{
    double c = cos(exact_roll(roll)), s = sin(exact_roll(roll));
    PcSteady v[4];
    int i;
    for (i = 0; i < 4; ++i) {
        double at[2] = { x + (i & 1) * 32 + sky[0], y + (i >> 1) * 32 - sky[1] };
        v[i].sxy = (uint32_t)(uint16_t)xy[i][1] << 16 | (uint16_t)xy[i][0];
        v[i].x = (float)(c * at[0] - s * at[1]);
        v[i].y = (float)(s * at[0] + c * at[1]);
        v[i].q = 1.0f;
        v[i].mid.x = v[i].x - (float)(c * skyStep[0] + s * skyStep[1]) * 0.5f;
        v[i].mid.y = v[i].y - (float)(s * skyStep[0] - c * skyStep[1]) * 0.5f;
        v[i].mid.q = 1.0f;
        v[i].mid.from = PC_BETWEEN_ALWAYS;
    }
    pc_steady_poly(cmd, &v[0], &v[1], &v[2], &v[3]);
}

static void exact_view(const void* m, const int* wholePosition, const int* wholeLookAt, int roll, int scale)
{
    static const double vertical[3] = { 0, 1, 0 };
    const MATRIX* used = m;
    double c = cos(exact_roll(roll)), s = sin(exact_roll(roll)), position[3], lookAt[3];
    double axis[3][3], view[3][3], inverse[3][3], turn[3][3], move[3], det = 0, length = 0;
    int i, j, k;
    orbit(wholePosition, wholeLookAt, position);
    orbit(wholeLookAt, wholePosition, lookAt);
    lookYaw = atan2(position[0] - lookAt[0], position[2] - lookAt[2]) * 2048.0 / 3.14159265358979;
    lookPitch = atan2(position[1] - lookAt[1], hypot(position[0] - lookAt[0], position[2] - lookAt[2])) * 2048.0
              / 3.14159265358979;
    memset(pc_steady_turn, 0, sizeof pc_steady_turn);
    memset(pc_steady_move, 0, sizeof pc_steady_move);
    for (i = 0; i < 3; ++i) {
        pc_steady_turn[i][i] = 1.0f;
        axis[2][i] = (i == 0 ? 1.0 : -1.0) * (position[i] - lookAt[i]);
        length += axis[2][i] * axis[2][i];
    }
    for (i = 0; i < 3; ++i) {
        axis[2][i] /= sqrt(length);
    }
    cross(axis[2], vertical, axis[0]);
    cross(axis[0], axis[2], axis[1]);
    for (j = 0; j < 3; ++j) {
        double sign = j == 0 ? -1.0 : 1.0, x = axis[0][j] * sign * 9.0 / 8.0, y = axis[1][j] * sign;
        view[0][j] = (c * x - s * y) * scale / 4096.0;
        view[1][j] = (s * x + c * y) * scale / 4096.0;
        view[2][j] = axis[2][j] * sign * scale / 4096.0;
    }
    for (i = 0; i < 3; ++i) {
        for (j = 0; j < 3; ++j) {
            int a = (j + 1) % 3, b = (j + 2) % 3, d = (i + 1) % 3, e = (i + 2) % 3;
            inverse[i][j] = ((double)used->m[a][d] * used->m[b][e] - (double)used->m[a][e] * used->m[b][d]) / 16777216.0;
        }
        det += inverse[i][0] * used->m[0][i] / 4096.0;
    }
    for (i = 0; i < 3; ++i) {
        move[i] = 0;
        for (j = 0; j < 3; ++j) {
            turn[i][j] = 0;
            for (k = 0; k < 3; ++k) {
                turn[i][j] += view[i][k] * inverse[k][j] / det; /* view = turn * used */
            }
            if (!(fabs(turn[i][j] - (i == j)) < 0.01)) {
                return; /* looking straight up or down: the view as it is */
            }
            move[i] -= view[i][j] * position[j] / 4096.0 + turn[i][j] * used->t[j];
        }
    }
    for (i = 0; i < 3; ++i) {
        for (j = 0; j < 3; ++j) {
            pc_steady_turn[i][j] = (float)turn[i][j];
        }
        pc_steady_move[i] = (float)move[i];
    }
}

void pc_steady_view(const void* m, const int* position, const int* lookAt, int roll, int scale)
{
    if (pc_steady_on) {
        exact_view(m, position, lookAt, roll, scale);
        pc_between_view(m);
    }
}
