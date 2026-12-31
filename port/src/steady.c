/* --steady-textures: see pc_steady.h. All of it is the host's: a save state
 * neither holds it nor needs it (polygons built before a load are drawn as
 * on the PS1, for one frame). */
#include "pc_gpu_gl.h"
#include "pc_platform.h"
#include "pc_steady.h"

#include "psx_types.h"
#include <libgte.h>

#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

PC_HOST int pc_steady_on;

typedef struct {
    uint32_t cmd; /* the polygon's address */
    int n;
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
    r->v[0] = *a;
    r->v[1] = *b;
    r->v[2] = *c;
    if (d != NULL) {
        r->v[3] = *d;
    }
}

int pc_steady_whole_textures(void)
{
    return pc_steady_on && pc_gpu_gl_on && pc_gpu_gl_filter != 0;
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
    return 1;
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
    length = sqrt(to[0] * to[0] + to[1] * to[1] + to[2] * to[2]);
    for (i = 0; known && along > length * 0.9999 && i < 3; ++i) {
        out[i] = from[i] + orbitWay[i] * length;
    }
}

static PC_HOST double sky[2], lookYaw, lookPitch;

void pc_steady_sky_scroll(int x, int y, int yaw, int pitch, int turnX, int turnY, int offsetX, int offsetY)
{
    double left = remainder(lookYaw - yaw, 4096.0), up = remainder(lookPitch - pitch, 4096.0);
    if (!(fabs(left) < 2.0 && fabs(up) < 2.0)) {
        left = up = 0; /* the sky's own angles */
    }
    sky[0] = (yaw + left) * turnX / 4096.0 - offsetX - x;
    sky[1] = offsetY - (pitch + up) * turnY / 4096.0 - y;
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
    }
    pc_steady_poly(cmd, &v[0], &v[1], &v[2], &v[3]);
}

void pc_steady_view(const void* m, const int* wholePosition, const int* wholeLookAt, int roll, int scale)
{
    static const double vertical[3] = { 0, 1, 0 };
    const MATRIX* used = m;
    double c = cos(exact_roll(roll)), s = sin(exact_roll(roll)), position[3], lookAt[3];
    double axis[3][3], view[3][3], inverse[3][3], turn[3][3], move[3], det = 0, length = 0;
    int i, j, k;
    if (!pc_steady_on) {
        return;
    }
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
