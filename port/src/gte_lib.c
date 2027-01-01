/* PsyQ libgte functions (the C-callable ones; the inline macros live in
 * pc_gte.h). Each is written in terms of the software GTE so register side
 * effects match the PS1 library: e.g. ApplyMatrix leaves `m` loaded as the
 * rotation matrix, which later GTE macros may rely on.
 */
#include "pc_gte.h"
#include "pc_platform.h"
#include "pc_steady.h"
#include "psx_types.h"
#include <libgte.h>

#include <string.h>

/* PsyQ defaults set by InitGeom: projection distance and average-Z factors. */
#define DEFAULT_H    1000
/* Average-Z scale factors (1.12 fixed point): 0x155 ~ 1/12 and 0x100 = 1/16,
 * i.e. the average of 3 or 4 Z values divided by 4 (the OT depth). */
#define DEFAULT_ZSF3 0x155
#define DEFAULT_ZSF4 0x100

void InitGeom(void)
{
    memset(pc_gte_data, 0, 32 * sizeof pc_gte_data[0]);
    memset(pc_gte_ctrl, 0, 32 * sizeof pc_gte_ctrl[0]);
    pc_gte_ctc2(26, DEFAULT_H);
    pc_gte_ctc2(29, DEFAULT_ZSF3);
    pc_gte_ctc2(30, DEFAULT_ZSF4);
}

void SetGeomOffset(long ofx, long ofy)
{
    pc_gte_ctc2(24, (uint32_t)(ofx << 16));
    pc_gte_ctc2(25, (uint32_t)(ofy << 16));
}

void SetGeomScreen(long h) { pc_gte_ctc2(26, (uint32_t)h); }

void SetFarColor(long rfc, long gfc, long bfc)
{
    pc_gte_ctc2(21, (uint32_t)(rfc << 4));
    pc_gte_ctc2(22, (uint32_t)(gfc << 4));
    pc_gte_ctc2(23, (uint32_t)(bfc << 4));
}

void SetRotMatrix(MATRIX* m) { gte_SetRotMatrix(m); }

void SetTransMatrix(MATRIX* m)
{
    gte_SetTransMatrix(m);
    pc_between_effect(m);
}

MATRIX* TransMatrix(MATRIX* m, VECTOR* v)
{
    m->t[0] = v->vx;
    m->t[1] = v->vy;
    m->t[2] = v->vz;
    return m;
}

/* Rotation of v0 by the current rotation matrix, without translation. */
static void rotate_v0(void) { pc_gte_mvmva(1, 0, 0, 0, 3); }

static void store_mac(VECTOR* out)
{
    out->vx = (long)(int32_t)pc_gte_mfc2(25);
    out->vy = (long)(int32_t)pc_gte_mfc2(26);
    out->vz = (long)(int32_t)pc_gte_mfc2(27);
}

VECTOR* ApplyMatrix(MATRIX* m, SVECTOR* v0, VECTOR* v1)
{
    gte_SetRotMatrix(m);
    gte_ldv0(v0);
    rotate_v0();
    store_mac(v1);
    return v1;
}

VECTOR* ApplyRotMatrix(SVECTOR* v0, VECTOR* v1)
{
    gte_ldv0(v0);
    rotate_v0();
    store_mac(v1);
    return v1;
}

SVECTOR* ApplyMatrixSV(MATRIX* m, SVECTOR* v0, SVECTOR* v1)
{
    gte_SetRotMatrix(m);
    gte_ldv0(v0);
    rotate_v0();
    gte_stsv(v1); /* IR1-3, saturated to 16 bits */
    return v1;
}

/* Long vector: the input does not fit the GTE's 16-bit vector registers, so
 * (like the PS1 library, which splits it) compute in full precision. v0 and
 * v1 may be the same vector. */
VECTOR* ApplyMatrixLV(MATRIX* m, VECTOR* v0, VECTOR* v1)
{
    int64_t in[3];
    int64_t out[3];
    int i;
    in[0] = v0->vx;
    in[1] = v0->vy;
    in[2] = v0->vz;
    for (i = 0; i < 3; ++i) {
        out[i] = ((int64_t)m->m[i][0] * in[0] + (int64_t)m->m[i][1] * in[1]
                     + (int64_t)m->m[i][2] * in[2])
              >> 12;
    }
    gte_SetRotMatrix(m);
    v1->vx = (long)out[0];
    v1->vy = (long)out[1];
    v1->vz = (long)out[2];
    return v1;
}

/* m2 = m0 * m1 (rotation) and m2.t = m0.R * m1.t + m0.t. Any of the three
 * may alias, so the result is built in a temporary. */
MATRIX* CompMatrix(MATRIX* m0, MATRIX* m1, MATRIX* m2)
{
    MATRIX r;
    int i, j;
    for (i = 0; i < 3; ++i) {
        for (j = 0; j < 3; ++j) {
            int32_t s = (int32_t)m0->m[i][0] * m1->m[0][j] + (int32_t)m0->m[i][1] * m1->m[1][j]
                      + (int32_t)m0->m[i][2] * m1->m[2][j];
            r.m[i][j] = (short)(s >> 12);
        }
        r.t[i] = (long)(((int64_t)m0->m[i][0] * m1->t[0] + (int64_t)m0->m[i][1] * m1->t[1]
                            + (int64_t)m0->m[i][2] * m1->t[2])
                           >> 12)
               + m0->t[i];
    }
    gte_SetRotMatrix(m0);
    gte_SetTransMatrix(m0);
    *m2 = r;
    return m2;
}

void RotTrans(SVECTOR* v0, VECTOR* v1, long* flag)
{
    gte_ldv0(v0);
    pc_gte_mvmva(1, 0, 0, 0, 0);
    store_mac(v1);
    if (flag != NULL) {
        *flag = 0;
    }
}

long RotTransPers(SVECTOR* v0, long* sxy, long* p, long* flag)
{
    gte_ldv0(v0);
    pc_gte_rtps(1, 0);
    if (sxy != NULL) *sxy = (long)pc_gte_mfc2(14);
    if (p != NULL) *p = (long)(int32_t)pc_gte_mfc2(8);
    if (flag != NULL) *flag = 0;
    return (long)(pc_gte_mfc2(19) >> 2);
}

static PC_HOST PcSteady average4[4];

/* Projects four vertices and returns the averaged Z (ordering table index). */
long RotAverage4(SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, SVECTOR* v3, long* sxy0, long* sxy1,
    long* sxy2, long* sxy3, long* p, long* flag)
{
    gte_ldv3(v0, v1, v2);
    pc_gte_rtpt(1, 0);
    if (sxy0 != NULL) *sxy0 = (long)pc_gte_mfc2(12);
    if (sxy1 != NULL) *sxy1 = (long)pc_gte_mfc2(13);
    if (sxy2 != NULL) *sxy2 = (long)pc_gte_mfc2(14);
    pc_steady_get(average4, 3);
    gte_ldv0(v3);
    pc_gte_rtps(1, 0);
    pc_steady_get(&average4[3], 1);
    if (sxy3 != NULL) *sxy3 = (long)pc_gte_mfc2(14);
    if (p != NULL) *p = (long)(int32_t)pc_gte_mfc2(8);
    if (flag != NULL) *flag = 0;
    pc_gte_avsz4();
    return (long)pc_gte_mfc2(7);
}

void pc_steady_average4(const void* w)
{
    pc_steady_poly(w, &average4[0], &average4[1], &average4[2], &average4[3]);
}

long RotTransPers4(SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, SVECTOR* v3, long* sxy0, long* sxy1,
    long* sxy2, long* sxy3, long* p, long* flag)
{
    return RotAverage4(v0, v1, v2, v3, sxy0, sxy1, sxy2, sxy3, p, flag);
}

/* Twice the signed area of the projected triangle: > 0 when front-facing. */
long NormalClip(long sxy0, long sxy1, long sxy2)
{
    pc_gte_mtc2(12, (uint32_t)sxy0);
    pc_gte_mtc2(13, (uint32_t)sxy1);
    pc_gte_mtc2(14, (uint32_t)sxy2);
    pc_gte_nclip();
    return (long)(int32_t)pc_gte_mfc2(24);
}
