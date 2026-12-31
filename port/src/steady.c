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
} Joint;

#define JOINTS 65536 /* by address / 32, a MATRIX: the PS1's 2 MB */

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
    int i;
    if (!pc_steady_on || (joints == NULL && (joints = calloc(JOINTS, sizeof *joints)) == NULL)) {
        return;
    }
    from = joint_find(parent);
    j.at = (uint32_t)(uintptr_t)m;
    pc_steady_last(j.t, j.cut);
    for (i = 0; i < 3; ++i) {
        if (j.cut[i] != 0.0f) { /* 0: nothing to cut, so no average either */
            j.cut[i] -= average;
        }
        if (from != NULL) {
            j.cut[i] += from->cut[i];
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
    float cut[3];
    if (pc_steady_on && joints != NULL && joint(m)->at == (uint32_t)(uintptr_t)m) {
        pc_steady_last(joint(m)->t, cut);
    }
}

void pc_steady_object(const void* m)
{
    record(m, NULL, 0.0f);
}

void pc_steady_root(const void* m, const void* camera, const short* position, const short* angles, const short* scale,
    const short* track, int size, const short* offset, int flat)
{
    const MATRIX* view = camera;
    double s[3], c[3], v[3], at[3], part[3];
    int i;
    if (joint_find(m) == NULL || !pc_steady_on || scale[0] != 4096 || scale[1] != 4096 || scale[2] != 4096) {
        return;
    }
    for (i = 0; i < 3; ++i) {
        s[i] = sin(angles[i] * 3.14159265358979 / 2048.0);
        c[i] = cos(angles[i] * 3.14159265358979 / 2048.0);
        v[i] = track[i] * size / 8192.0;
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
        if (!(fabs(part[i]) < 3.5)) {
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
        *joint(m) = copy;
    }
}

void pc_steady_joint_use(const void* m)
{
    const Joint* j = pc_steady_on ? joint_find(m) : NULL;
    if (j != NULL) {
        memcpy(pc_steady_shift, j->cut, sizeof pc_steady_shift);
    } else {
        memset(pc_steady_shift, 0, sizeof pc_steady_shift);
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

void pc_steady_view(const void* m, const int* position, const int* lookAt, int roll, int scale)
{
    static const double vertical[3] = { 0, 1, 0 };
    const MATRIX* used = m;
    double c = cos(roll * 3.14159265358979 / 2048.0), s = sin(roll * 3.14159265358979 / 2048.0);
    double axis[3][3], view[3][3], inverse[3][3], turn[3][3], move[3], det = 0, length = 0;
    int i, j, k;
    if (!pc_steady_on) {
        return;
    }
    memset(pc_steady_turn, 0, sizeof pc_steady_turn);
    memset(pc_steady_move, 0, sizeof pc_steady_move);
    for (i = 0; i < 3; ++i) {
        pc_steady_turn[i][i] = 1.0f;
        axis[2][i] = (i == 0 ? 1.0 : -1.0) * ((double)position[i] - lookAt[i]);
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
