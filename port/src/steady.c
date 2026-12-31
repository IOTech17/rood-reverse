/* --steady-textures: see pc_steady.h. All of it is the host's: a save state
 * neither holds it nor needs it (polygons built before a load are drawn as
 * on the PS1, for one frame). */
#include "pc_platform.h"
#include "pc_steady.h"

#include "psx_types.h"
#include <libgte.h>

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

#define JOINTS 16384 /* by address / 32, a MATRIX */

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

void pc_steady_joint(const void* m, const void* parent)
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
    for (i = 0; from != NULL && i < 3; ++i) {
        j.cut[i] += from->cut[i];
    }
    *joint(m) = j;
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
