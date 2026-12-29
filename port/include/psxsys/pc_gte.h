/* Software GTE (PS1 Geometry Transformation Engine) for the PC build.
 *
 * Replaces the MIPS coprocessor-2 inline asm of PsyQ <inline_c.h> and
 * src/include/vs_inline_c.h with C calls into port/src/gte.c. Register numbers
 * and command semantics follow the hardware (see psx-spx "GTE").
 */
#pragma once
#include <stdint.h>

extern uint32_t pc_gte_data[32]; /* cop2 data registers  (mtc2/mfc2) */
extern uint32_t pc_gte_ctrl[32]; /* cop2 control registers (ctc2/cfc2) */

void     pc_gte_mtc2(int reg, uint32_t value);
uint32_t pc_gte_mfc2(int reg);
void     pc_gte_ctc2(int reg, uint32_t value);
uint32_t pc_gte_cfc2(int reg);

/* Commands. sf: shift fraction (1 = >>12), lm: clamp IR to 0 instead of -0x8000. */
void pc_gte_rtps(int sf, int lm);
void pc_gte_rtpt(int sf, int lm);
void pc_gte_nclip(void);
void pc_gte_avsz3(void);
void pc_gte_avsz4(void);
void pc_gte_sqr(int sf, int lm);
void pc_gte_dpcs(int sf, int lm);
/* mx: 0 RT, 1 LLM, 2 LCM; v: 0-2 V0-V2, 3 IR; cv: 0 TR, 1 BK, 2 FC, 3 none */
void pc_gte_mvmva(int sf, int lm, int mx, int v, int cv);

/* Screen shape (--aspect W:H, default 4:3). Wider than 4:3, perspective
 * projection squeezes screen X by (4/3) / (W/H), so more of the world fits
 * in the PS1 picture, which the window then stretches to W:H. */
extern int pc_aspect_w, pc_aspect_h;

#define PC_GTE_LW(p, off) (*(uint32_t*)((char*)(p) + (off)))

/* ---- vs_inline_c.h ---- */
#define gte_SetTransVector2(r0)                                                          \
    do {                                                                                 \
        pc_gte_ctc2(5, PC_GTE_LW(r0, 0));                                                \
        pc_gte_ctc2(6, PC_GTE_LW(r0, 4));                                                \
        pc_gte_ctc2(7, PC_GTE_LW(r0, 8));                                                \
    } while (0)
#define gte_rtv0tr2()   pc_gte_mvmva(1, 0, 0, 0, 0)
#define gte_rtps2()     pc_gte_rtps(1, 0)
#define gte_rtpt2()     pc_gte_rtpt(1, 0)
#define gte_rtps_b2()   pc_gte_rtps(1, 0)
#define gte_nclip2()    pc_gte_nclip()
#define gte_avsz3_2()   pc_gte_avsz3()
#define gte_dpcs2()     pc_gte_dpcs(1, 0)
#define gte_sqr0_1nop() pc_gte_sqr(0, 0)
#define gte_llv0bk_b2() pc_gte_mvmva(1, 0, 1, 0, 1)
#define gte_llv1bk_b2() pc_gte_mvmva(1, 0, 1, 1, 1)
#define gte_llv2bk_b2() pc_gte_mvmva(1, 0, 1, 2, 1)
#define gte_zrtr()                                                                       \
    do {                                                                                 \
        pc_gte_ctc2(5, 0);                                                               \
        pc_gte_ctc2(6, 0);                                                               \
        pc_gte_ctc2(7, 0);                                                               \
    } while (0)
#define gte_ldir1ir2(r0, r1)                                                             \
    do {                                                                                 \
        pc_gte_mtc2(9, (uint32_t)(r0));                                                  \
        pc_gte_mtc2(10, (uint32_t)(r1));                                                 \
    } while (0)
#define gte_stmac1mac2(r0, r1)                                                           \
    do {                                                                                 \
        (r0) = pc_gte_mfc2(25);                                                          \
        (r1) = pc_gte_mfc2(26);                                                          \
    } while (0)
#define gte_stlzcr(r0) ((r0) = pc_gte_mfc2(31))
/* In the MIPS macro the outputs r1-r4 are %0-%3 and the input r0 is %4, so
 * "ctc2 %4, $8" loads r0: the light matrix goes in order, r0 first. */
#define gte_ldlm2(r0, r1, r2, r3, r4)                                                    \
    do {                                                                                 \
        pc_gte_ctc2(8, (uint32_t)(r0));                                                  \
        pc_gte_ctc2(9, (uint32_t)(r1));                                                  \
        pc_gte_ctc2(10, (uint32_t)(r2));                                                 \
        pc_gte_ctc2(11, (uint32_t)(r3));                                                 \
        pc_gte_ctc2(12, (uint32_t)(r4));                                                 \
    } while (0)
#define gte_ldbkdir2(r0, r1, r2)                                                         \
    do {                                                                                 \
        pc_gte_ctc2(13, (uint32_t)(r0));                                                 \
        pc_gte_ctc2(14, (uint32_t)(r1));                                                 \
        pc_gte_ctc2(15, (uint32_t)(r2));                                                 \
    } while (0)
#define gte_ldv0ir2(r0, r1, r2)                                                          \
    do {                                                                                 \
        (r0) = pc_gte_mfc2(9);                                                           \
        (r1) = pc_gte_mfc2(10);                                                          \
        (r2) = pc_gte_mfc2(11);                                                          \
        (r0) = ((uint32_t)(r0) & 0xFFFF) | ((uint32_t)(r1) << 16);                       \
        pc_gte_mtc2(0, (uint32_t)(r0));                                                  \
        pc_gte_mtc2(1, (uint32_t)(r2));                                                  \
    } while (0)
/* r0 = vx | vy << 16, r1 = vz. In the MIPS macro the output r1 is %0 and the
 * input r0 is %1, so "mtc2 %1, $0" loads r0 into VXY0. */
#define gte_ldv0reg(r0, r1)                                                              \
    do {                                                                                 \
        pc_gte_mtc2(0, (uint32_t)(r0));                                                  \
        pc_gte_mtc2(1, (uint32_t)(r1));                                                  \
    } while (0)
#define gte_ldv0reg_ro(r0, r1)                                                           \
    do {                                                                                 \
        pc_gte_mtc2(0, (uint32_t)(r0));                                                  \
        pc_gte_mtc2(1, (uint32_t)(r1));                                                  \
    } while (0)
#define gte_ldv1reg_ro(r0, r1)                                                           \
    do {                                                                                 \
        pc_gte_mtc2(2, (uint32_t)(r0));                                                  \
        pc_gte_mtc2(3, (uint32_t)(r1));                                                  \
    } while (0)
#define gte_ldv2reg_ro(r0, r1)                                                           \
    do {                                                                                 \
        pc_gte_mtc2(4, (uint32_t)(r0));                                                  \
        pc_gte_mtc2(5, (uint32_t)(r1));                                                  \
    } while (0)
#define gte_ldvxy0(r0)          pc_gte_mtc2(0, PC_GTE_LW(r0, 0))
#define gte_ldvxy1(r0)          pc_gte_mtc2(2, PC_GTE_LW(r0, 0))
#define gte_ldvxy2(r0)          pc_gte_mtc2(4, PC_GTE_LW(r0, 0))
#define gte_ldcr(r0, reg)       pc_gte_ctc2(reg, (uint32_t)(r0))
#define gte_stsxy2reg(r0)       ((r0) = pc_gte_mfc2(14))
#define gte_stsz3reg(r0)        ((r0) = pc_gte_mfc2(19))
#define gte_stmac2reg(r0)       ((r0) = pc_gte_mfc2(26))
#define gte_stir1ir2reg(r0, r1)                                                          \
    do {                                                                                 \
        (r0) = pc_gte_mfc2(9);                                                           \
        (r1) = pc_gte_mfc2(10);                                                          \
    } while (0)

/* ---- PsyQ <inline_c.h> subset used by the game ---- */
#define gte_ldv0(r0)                                                                     \
    do {                                                                                 \
        pc_gte_mtc2(0, PC_GTE_LW(r0, 0));                                                \
        pc_gte_mtc2(1, PC_GTE_LW(r0, 4));                                                \
    } while (0)
#define gte_ldv3(r0, r1, r2)                                                             \
    do {                                                                                 \
        pc_gte_mtc2(0, PC_GTE_LW(r0, 0));                                                \
        pc_gte_mtc2(1, PC_GTE_LW(r0, 4));                                                \
        pc_gte_mtc2(2, PC_GTE_LW(r1, 0));                                                \
        pc_gte_mtc2(3, PC_GTE_LW(r1, 4));                                                \
        pc_gte_mtc2(4, PC_GTE_LW(r2, 0));                                                \
        pc_gte_mtc2(5, PC_GTE_LW(r2, 4));                                                \
    } while (0)
#define gte_ldrgb(r0)       pc_gte_mtc2(6, PC_GTE_LW(r0, 0))
#define gte_lddp(r0)        pc_gte_mtc2(8, (uint32_t)(r0))
#define gte_ldlzc(r0)       pc_gte_mtc2(30, (uint32_t)(r0))
#define gte_ldsz3(r0, r1, r2)                                                            \
    do {                                                                                 \
        pc_gte_mtc2(17, (uint32_t)(r0));                                                 \
        pc_gte_mtc2(18, (uint32_t)(r1));                                                 \
        pc_gte_mtc2(19, (uint32_t)(r2));                                                 \
    } while (0)
#define gte_ldsxy3(r0, r1, r2)                                                           \
    do {                                                                                 \
        pc_gte_mtc2(12, (uint32_t)(r0));                                                 \
        pc_gte_mtc2(13, (uint32_t)(r1));                                                 \
        pc_gte_mtc2(14, (uint32_t)(r2));                                                 \
    } while (0)
#define gte_ldbkdir(r0, r1, r2)                                                          \
    do {                                                                                 \
        pc_gte_ctc2(13, (uint32_t)(r0));                                                 \
        pc_gte_ctc2(14, (uint32_t)(r1));                                                 \
        pc_gte_ctc2(15, (uint32_t)(r2));                                                 \
    } while (0)
#define gte_ldfcdir(r0, r1, r2)                                                          \
    do {                                                                                 \
        pc_gte_ctc2(21, (uint32_t)(r0));                                                 \
        pc_gte_ctc2(22, (uint32_t)(r1));                                                 \
        pc_gte_ctc2(23, (uint32_t)(r2));                                                 \
    } while (0)
#define gte_SetRotMatrix(r0)                                                             \
    do {                                                                                 \
        pc_gte_ctc2(0, PC_GTE_LW(r0, 0));                                                \
        pc_gte_ctc2(1, PC_GTE_LW(r0, 4));                                                \
        pc_gte_ctc2(2, PC_GTE_LW(r0, 8));                                                \
        pc_gte_ctc2(3, PC_GTE_LW(r0, 12));                                               \
        pc_gte_ctc2(4, PC_GTE_LW(r0, 16));                                               \
    } while (0)
/* MATRIX: short m[3][3] (18 bytes, padded to 20) then long t[3] at offset 20 */
#define gte_SetTransMatrix(r0)                                                           \
    do {                                                                                 \
        pc_gte_ctc2(5, PC_GTE_LW(r0, 20));                                               \
        pc_gte_ctc2(6, PC_GTE_LW(r0, 24));                                               \
        pc_gte_ctc2(7, PC_GTE_LW(r0, 28));                                               \
    } while (0)
#define gte_SetTransVector(r0) gte_SetTransVector2(r0)
#define gte_ReadGeomOffset(r0, r1)                                                       \
    do {                                                                                 \
        *(int32_t*)(r0) = (int32_t)pc_gte_cfc2(24) >> 16;                                \
        *(int32_t*)(r1) = (int32_t)pc_gte_cfc2(25) >> 16;                                \
    } while (0)

#define gte_stsxy(r0)  (PC_GTE_LW(r0, 0) = pc_gte_mfc2(14))
#define gte_stsxy0(r0) (PC_GTE_LW(r0, 0) = pc_gte_mfc2(12))
#define gte_stsxy1(r0) (PC_GTE_LW(r0, 0) = pc_gte_mfc2(13))
#define gte_stsxy2(r0) (PC_GTE_LW(r0, 0) = pc_gte_mfc2(14))
#define gte_stsxy3(r0, r1, r2)                                                           \
    do {                                                                                 \
        PC_GTE_LW(r0, 0) = pc_gte_mfc2(12);                                              \
        PC_GTE_LW(r1, 0) = pc_gte_mfc2(13);                                              \
        PC_GTE_LW(r2, 0) = pc_gte_mfc2(14);                                              \
    } while (0)
#define gte_stsz(r0)    (PC_GTE_LW(r0, 0) = pc_gte_mfc2(19))
#define gte_stsz3(r0, r1, r2)                                                            \
    do {                                                                                 \
        PC_GTE_LW(r0, 0) = pc_gte_mfc2(17);                                              \
        PC_GTE_LW(r1, 0) = pc_gte_mfc2(18);                                              \
        PC_GTE_LW(r2, 0) = pc_gte_mfc2(19);                                              \
    } while (0)
#define gte_stotz(r0)   (PC_GTE_LW(r0, 0) = pc_gte_mfc2(7))
#define gte_stopz(r0)   (PC_GTE_LW(r0, 0) = pc_gte_mfc2(24))
#define gte_stszotz(r0) (PC_GTE_LW(r0, 0) = (uint32_t)((int32_t)pc_gte_mfc2(19) >> 2))
#define gte_strgb(r0)   (PC_GTE_LW(r0, 0) = pc_gte_mfc2(22))
#define gte_stlvnl(r0)                                                                   \
    do {                                                                                 \
        PC_GTE_LW(r0, 0) = pc_gte_mfc2(25);                                              \
        PC_GTE_LW(r0, 4) = pc_gte_mfc2(26);                                              \
        PC_GTE_LW(r0, 8) = pc_gte_mfc2(27);                                              \
    } while (0)
/* SVECTOR store of IR1-IR3 */
#define gte_stsv(r0)                                                                     \
    do {                                                                                 \
        ((int16_t*)(r0))[0] = (int16_t)pc_gte_mfc2(9);                                   \
        ((int16_t*)(r0))[1] = (int16_t)pc_gte_mfc2(10);                                  \
        ((int16_t*)(r0))[2] = (int16_t)pc_gte_mfc2(11);                                  \
    } while (0)
