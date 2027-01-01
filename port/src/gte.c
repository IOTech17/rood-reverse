/* Software GTE. Integer behaviour follows the hardware (psx-spx "Geometry
 * Transformation Engine"), so the game's fixed-point maths is unchanged. FLAG
 * bits are not tracked yet: the game never reads them. */
#include "pc_gte.h"
#include "pc_hud.h"
#include "pc_platform.h"
#include "pc_steady.h"

#include <string.h>

uint32_t pc_gte_data[32];
PC_HOST int pc_aspect_w = 4, pc_aspect_h = 3;
uint32_t pc_gte_ctrl[32];

#define D pc_gte_data
#define C pc_gte_ctrl

static int32_t s16lo(uint32_t v) { return (int16_t)(v & 0xFFFF); }
static int32_t s16hi(uint32_t v) { return (int16_t)(v >> 16); }

static int32_t clampi(int64_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : v > hi ? hi : (int32_t)v;
}

/* Leading-zero/one count of LZCS. */
static uint32_t lzc(uint32_t v)
{
    uint32_t n = 0;
    uint32_t bit = v & 0x80000000u;
    while (n < 32 && ((v << n) & 0x80000000u) == bit) {
        ++n;
    }
    return n;
}

void pc_gte_mtc2(int reg, uint32_t v)
{
    switch (reg) {
    case 1: case 3: case 5: case 8: case 9: case 10: case 11:
        D[reg] = (uint32_t)s16lo(v);
        break;
    case 7: case 16: case 17: case 18: case 19:
        D[reg] = v & 0xFFFF;
        break;
    case 15: /* SXYP: push the screen XY FIFO */
        D[12] = D[13];
        D[13] = D[14];
        D[14] = v;
        break;
    case 28: /* IRGB: 5:5:5 to IR1-3 */
        D[9] = (v & 0x1F) << 7;
        D[10] = ((v >> 5) & 0x1F) << 7;
        D[11] = ((v >> 10) & 0x1F) << 7;
        break;
    case 29: case 31:
        break; /* read-only */
    case 30:
        D[30] = v;
        D[31] = lzc(v);
        break;
    default:
        D[reg] = v;
        break;
    }
}

uint32_t pc_gte_mfc2(int reg)
{
    switch (reg) {
    case 15:
        return D[14];
    case 28: case 29: {
        uint32_t r = clampi(s16lo(D[9]) >> 7, 0, 0x1F);
        uint32_t g = clampi(s16lo(D[10]) >> 7, 0, 0x1F);
        uint32_t b = clampi(s16lo(D[11]) >> 7, 0, 0x1F);
        return r | (g << 5) | (b << 10);
    }
    default:
        return D[reg];
    }
}

void pc_gte_ctc2(int reg, uint32_t v)
{
    switch (reg) {
    case 4: case 12: case 20: case 26: case 27: case 29: case 30:
        C[reg] = (uint32_t)s16lo(v);
        break;
    default:
        C[reg] = v;
        break;
    }
}

uint32_t pc_gte_cfc2(int reg)
{
    if (reg == 26) {
        return (uint32_t)s16lo(C[26]); /* H reads back sign-extended */
    }
    return C[reg];
}

/* Element (row, col) of matrix mx: 0 rotation (ctrl 0-4), 1 light (8-12), 2 light colour (16-20). */
static int32_t mat(int mx, int row, int col)
{
    int i = row * 3 + col;
    uint32_t w = C[mx * 8 + i / 2];
    return (i & 1) ? s16hi(w) : s16lo(w);
}

static void vec(int v, int32_t out[3])
{
    if (v == 3) {
        out[0] = s16lo(D[9]);
        out[1] = s16lo(D[10]);
        out[2] = s16lo(D[11]);
    } else {
        out[0] = s16lo(D[v * 2]);
        out[1] = s16hi(D[v * 2]);
        out[2] = s16lo(D[v * 2 + 1]);
    }
}

static void set_mac_ir(int64_t m1, int64_t m2, int64_t m3, int sf, int lm)
{
    int32_t lo = lm ? 0 : -0x8000;
    int sh = sf ? 12 : 0;
    D[25] = (uint32_t)(int32_t)(m1 >> sh);
    D[26] = (uint32_t)(int32_t)(m2 >> sh);
    D[27] = (uint32_t)(int32_t)(m3 >> sh);
    D[9] = (uint32_t)clampi((int32_t)D[25], lo, 0x7FFF);
    D[10] = (uint32_t)clampi((int32_t)D[26], lo, 0x7FFF);
    D[11] = (uint32_t)clampi((int32_t)D[27], lo, 0x7FFF);
}

/* --steady-textures: what the last multiplication's >> 12 cut off. */
static PC_HOST float lost[3];

void pc_gte_mvmva(int sf, int lm, int mx, int v, int cv)
{
    int32_t in[3];
    int64_t m[3];
    int r;
    vec(v, in);
    for (r = 0; r < 3; ++r) {
        int64_t t = 0;
        if (cv == 0) {
            t = (int64_t)(int32_t)C[5 + r] << 12;
        } else if (cv == 1) {
            t = (int64_t)(int32_t)C[13 + r] << 12;
        } else if (cv == 2) {
            t = (int64_t)(int32_t)C[21 + r] << 12;
        }
        m[r] = t + (int64_t)mat(mx, r, 0) * in[0] + (int64_t)mat(mx, r, 1) * in[1]
             + (int64_t)mat(mx, r, 2) * in[2];
    }
    set_mac_ir(m[0], m[1], m[2], sf, lm);
    if (pc_steady_on) {
        for (r = 0; r < 3; ++r) {
            lost[r] = (float)(m[r] & 4095) / 4096.0f;
        }
    }
}

static void push_sz(uint32_t z)
{
    D[16] = D[17];
    D[17] = D[18];
    D[18] = D[19];
    D[19] = z;
}

static void push_sxy(int32_t x, int32_t y)
{
    D[12] = D[13];
    D[13] = D[14];
    D[14] = ((uint32_t)x & 0xFFFF) | ((uint32_t)y << 16);
}

static void push_rgb(int32_t r, int32_t g, int32_t b)
{
    D[20] = D[21];
    D[21] = D[22];
    D[22] = (uint32_t)clampi(r, 0, 255) | ((uint32_t)clampi(g, 0, 255) << 8)
          | ((uint32_t)clampi(b, 0, 255) << 16) | (D[6] & 0xFF000000u);
}

/* --steady-textures: the results of the last three projections before their
 * rounding, beside the SXY registers. */
static PC_HOST PcSteady steady[3];
PC_HOST float pc_steady_shift[3], pc_steady_bend[3][3];

static void keep_exact(int v)
{
    double h = C[26] & 0xFFFF, in_view[3], at[3], q;
    int32_t in[3];
    PcSteady* o = &steady[2];
    int r;
    steady[0] = steady[1];
    steady[1] = steady[2];
    vec(v, in);
    for (r = 0; r < 3; ++r) {
        in_view[r] = (int32_t)C[5 + r]
              + ((double)mat(0, r, 0) * in[0] + (double)mat(0, r, 1) * in[1] + (double)mat(0, r, 2) * in[2]) / 4096.0
              + pc_steady_bend[r][0] * in[0] + pc_steady_bend[r][1] * in[1] + pc_steady_bend[r][2] * in[2] + pc_steady_shift[r];
    }
    for (r = 0; r < 3; ++r) {
        at[r] = pc_steady_turn[r][0] * in_view[0] + pc_steady_turn[r][1] * in_view[1] + pc_steady_turn[r][2] * in_view[2]
              + pc_steady_move[r];
    }
    /* The GTE enlarges at most (almost) twice: what is nearer than H / 2 is
     * drawn as if it were there, and scenes are staged with that. */
    q = at[2] * 2.0 > h ? ((int)h == pc_steady_zoom_whole ? pc_steady_zoom_exact : h) / at[2] : 131071.0 / 65536.0;
    o->sxy = D[14];
    o->q = (float)q;
    o->y = (float)(at[1] * q + (int32_t)C[25] / 65536.0);
    if (pc_aspect_w * 3 != pc_aspect_h * 4 && pc_hud_x < 0 && !(pc_hud_on && pc_hud_flat == 1)) {
        q = q * (4 * pc_aspect_h) / (3 * pc_aspect_w); /* as rtp() */
    }
    o->x = (float)(at[0] * q + (int32_t)C[24] / 65536.0);
    o->mid.from = 0;
    if (pc_between_on) {
        int wide = pc_aspect_w * 3 != pc_aspect_h * 4 && pc_hud_x < 0 && !(pc_hud_on && pc_hud_flat == 1);
        pc_between_point((const int32_t*)C, (const int32_t*)&C[24], (int)h,
            (int)h == pc_steady_zoom_whole ? pc_steady_zoom_exact : h,
            wide ? (4.0 * pc_aspect_h) / (3 * pc_aspect_w) : 1.0, in, D[14], &o->mid);
    }
}

double pc_steady_depth(const PcSteady* p)
{
    int h = C[26] & 0xFFFF;
    return (h == pc_steady_zoom_whole ? pc_steady_zoom_exact : h) / p->q;
}

void pc_steady_get(PcSteady* out, int n)
{
    if (pc_steady_on) {
        memcpy(out, &steady[3 - n], (size_t)n * sizeof *out);
    }
}

void pc_steady_last(int32_t t[3], float cut[3], float v[3])
{
    int32_t in[3];
    int r;
    vec(0, in);
    for (r = 0; r < 3; ++r) {
        t[r] = (int32_t)D[25 + r];
        cut[r] = lost[r];
        v[r] = (float)in[r];
    }
}

static void rtp(int v, int sf, int lm, int last)
{
    uint32_t h = C[26] & 0xFFFF;
    uint32_t sz;
    uint32_t n;
    int64_t mac0;
    pc_gte_mvmva(sf, lm, 0, v, 0);
    sz = (uint32_t)clampi((int32_t)D[27] >> (sf ? 0 : 12), 0, 0xFFFF);
    push_sz(sz);
    if (sz > h / 2) {
        n = (uint32_t)((((uint64_t)h << 17) / sz + 1) >> 1);
        if (n > 0x1FFFF) {
            n = 0x1FFFF;
        }
    } else {
        n = 0x1FFFF;
    }
    mac0 = (int64_t)n * s16lo(D[9]);
    if (pc_aspect_w * 3 != pc_aspect_h * 4 && pc_hud_x < 0 && !(pc_hud_on && pc_hud_flat == 1)) {
        mac0 = mac0 * (4 * pc_aspect_h) / (3 * pc_aspect_w); /* --aspect: see pc_gte.h */
    }
    mac0 += (int32_t)C[24];
    {
        int32_t sx = clampi(mac0 >> 16, -0x400, 0x3FF);
        int32_t sy;
        mac0 = (int64_t)n * s16lo(D[10]) + (int32_t)C[25];
        sy = clampi(mac0 >> 16, -0x400, 0x3FF);
        push_sxy(sx, sy);
    }
    if (pc_steady_on) {
        keep_exact(v);
    }
    if (last) {
        mac0 = (int64_t)n * (int32_t)C[27] + (int32_t)C[28];
        D[24] = (uint32_t)(int32_t)mac0;
        D[8] = (uint32_t)clampi(mac0 >> 12, 0, 0x1000);
    }
}

void pc_gte_rtps(int sf, int lm) { rtp(0, sf, lm, 1); }

void pc_gte_rtpt(int sf, int lm)
{
    rtp(0, sf, lm, 0);
    rtp(1, sf, lm, 0);
    rtp(2, sf, lm, 1);
}

void pc_gte_nclip(void)
{
    int64_t x0 = s16lo(D[12]), y0 = s16hi(D[12]);
    int64_t x1 = s16lo(D[13]), y1 = s16hi(D[13]);
    int64_t x2 = s16lo(D[14]), y2 = s16hi(D[14]);
    D[24] = (uint32_t)(int32_t)(x0 * y1 + x1 * y2 + x2 * y0 - x0 * y2 - x1 * y0 - x2 * y1);
}

void pc_gte_avsz3(void)
{
    int64_t m = (int64_t)(int32_t)C[29] * (int64_t)(D[17] + D[18] + D[19]);
    D[24] = (uint32_t)(int32_t)m;
    D[7] = (uint32_t)clampi(m >> 12, 0, 0xFFFF);
}

void pc_gte_avsz4(void)
{
    int64_t m = (int64_t)(int32_t)C[30] * (int64_t)(D[16] + D[17] + D[18] + D[19]);
    D[24] = (uint32_t)(int32_t)m;
    D[7] = (uint32_t)clampi(m >> 12, 0, 0xFFFF);
}

void pc_gte_sqr(int sf, int lm)
{
    int64_t a = s16lo(D[9]), b = s16lo(D[10]), c = s16lo(D[11]);
    set_mac_ir(a * a, b * b, c * c, sf, lm);
}

void pc_gte_dpcs(int sf, int lm)
{
    int32_t ir0 = s16lo(D[8]);
    int64_t col[3];
    int64_t out[3];
    int i;
    col[0] = (int64_t)(D[6] & 0xFF) << 16;
    col[1] = (int64_t)((D[6] >> 8) & 0xFF) << 16;
    col[2] = (int64_t)((D[6] >> 16) & 0xFF) << 16;
    for (i = 0; i < 3; ++i) {
        int64_t fc = (int64_t)(int32_t)C[21 + i] << 12;
        int32_t diff = clampi((fc - col[i]) >> (sf ? 12 : 0), -0x8000, 0x7FFF);
        out[i] = (col[i] + (int64_t)ir0 * diff);
    }
    set_mac_ir(out[0], out[1], out[2], sf, lm);
    push_rgb((int32_t)D[25] >> 4, (int32_t)D[26] >> 4, (int32_t)D[27] >> 4);
}
