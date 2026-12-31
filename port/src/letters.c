/* --smooth-text: see pc_letters.h. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "pc_gpu.h"
#include "pc_gpu_backend.h"
#include "pc_letters.h"
#include "pc_platform.h"
#include "pc_texpack.h"

enum {
    K = 6,                       /* points per texel */
    MARGIN = 2 * K,              /* around a letter: empty */
    SIDE = PC_LETTER * K,        /* a letter */
    WIDE = SIDE + 2 * MARGIN
};

PC_HOST int pc_letters_on;
static PC_HOST int changed = 1;
static PC_HOST unsigned texture;
static PC_HOST uint64_t hash;

typedef float Field[WIDE][WIDE];
typedef struct {
    Field level, xx, yy, xy, along, most;
} Work;

void pc_letters_dirty(int x0, int y0, int x1, int y1)
{
    changed |= x0 < PC_FONT_X + PC_FONT_W / 4 && x1 >= PC_FONT_X && y0 < PC_FONT_H && y1 >= 0;
}

static float texel(int cx, int cy, int x, int y)
{
    int u = cx * PC_LETTER + x;
    if (x < 0 || y < 0 || x >= PC_LETTER || y >= PC_LETTER) {
        return 0.0f;
    }
    return (float)(pc_vram[cy * PC_LETTER + y][PC_FONT_X + u / 4] >> (u % 4 * 4) & 15) / 15.0f;
}

static float at(const Field f, int x, int y)
{
    return x < 0 || y < 0 || x >= WIDE || y >= WIDE ? 0.0f : f[y][x];
}

static float between(const Field f, float x, float y)
{
    int ix = (int)floorf(x), iy = (int)floorf(y);
    float tx = x - (float)ix, ty = y - (float)iy;
    return (at(f, ix, iy) * (1 - tx) + at(f, ix + 1, iy) * tx) * (1 - ty)
        + (at(f, ix, iy + 1) * (1 - tx) + at(f, ix + 1, iy + 1) * tx) * ty;
}

/* A letter enlarged into out (rows of pitch pixels). Its levels are averaged
 * along the strokes, whose direction is the one the levels change least in:
 * their steps go, their ends and corners stay. The edge is then made steeper
 * around half of the stroke's own level: a cut at a fixed level would lose
 * the thin strokes, which cover less than half a texel. */
static void enlarge(Work* w, int cx, int cy, uint8_t* out, int pitch)
{
    for (int y = 0; y < WIDE; ++y) {
        for (int x = 0; x < WIDE; ++x) {
            float fx = ((float)(x - MARGIN) + 0.5f) / K - 0.5f, fy = ((float)(y - MARGIN) + 0.5f) / K - 0.5f;
            int ix = (int)floorf(fx), iy = (int)floorf(fy);
            float tx = fx - (float)ix, ty = fy - (float)iy;
            w->level[y][x] = (texel(cx, cy, ix, iy) * (1 - tx) + texel(cx, cy, ix + 1, iy) * tx) * (1 - ty)
                + (texel(cx, cy, ix, iy + 1) * (1 - tx) + texel(cx, cy, ix + 1, iy + 1) * tx) * ty;
        }
    }
    for (int y = 0; y < WIDE; ++y) {
        for (int x = 0; x < WIDE; ++x) {
            float gx = at(w->level, x + K / 2, y) - at(w->level, x - K / 2, y);
            float gy = at(w->level, x, y + K / 2) - at(w->level, x, y - K / 2);
            w->xx[y][x] = gx * gx;
            w->yy[y][x] = gy * gy;
            w->xy[y][x] = gx * gy;
        }
    }
    for (int y = 0; y < WIDE; ++y) {
        for (int x = 0; x < WIDE; ++x) {
            float xx = 0, yy = 0, xy = 0, sum = 0, weights = 0;
            for (int j = -2; j <= 2; ++j) {
                for (int i = -2; i <= 2; ++i) {
                    static const float weight[3] = { 1.0f, 0.7788f, 0.3679f };
                    float g = weight[abs(i)] * weight[abs(j)];
                    xx += g * at(w->xx, x + i * K / 2, y + j * K / 2);
                    yy += g * at(w->yy, x + i * K / 2, y + j * K / 2);
                    xy += g * at(w->xy, x + i * K / 2, y + j * K / 2);
                }
            }
            if (xx + yy == 0) { /* nothing near, or evenly full */
                w->along[y][x] = w->level[y][x];
                continue;
            }
            float angle = 0.5f * atan2f(2 * xy, xx - yy) + 1.5708f;
            float sure = hypotf(xx - yy, 2 * xy) / (xx + yy + 0.001f); /* 0 where strokes meet */
            float dx = cosf(angle) * sure * K, dy = sinf(angle) * sure * K;
            for (int i = -3; i <= 3; ++i) {
                float t = 0.4f * (float)i, g = expf(-t * t);
                sum += g * between(w->level, (float)x + dx * t, (float)y + dy * t);
                weights += g;
            }
            w->along[y][x] = sum / weights;
        }
    }
    for (int y = 0; y < WIDE; ++y) { /* the stroke's level: the highest within a texel */
        for (int x = 0; x < WIDE; ++x) {
            float most = 0;
            for (int j = -K; j <= K; j += 2) {
                for (int i = -K; i <= K; i += 2) {
                    if (i * i + j * j <= K * K) {
                        most = fmaxf(most, at(w->along, x + i, y + j));
                    }
                }
            }
            w->most[y][x] = most;
        }
    }
    for (int y = 0; y < SIDE; ++y) {
        for (int x = 0; x < SIDE; ++x) {
            float most = 0, v = w->along[y + MARGIN][x + MARGIN];
            for (int j = -2; j <= 2; ++j) {
                for (int i = -2; i <= 2; ++i) {
                    most += w->most[y + MARGIN + j][x + MARGIN + i] / 25.0f;
                }
            }
            v = fminf(fmaxf((v / fmaxf(most, 0.05f) - 0.5f) * 2.0f + 0.5f, 0.0f), 1.0f) * fminf(most * 1.6f, 1.0f);
            memset(out + y * pitch + x * 4, (int)(v * 255.0f + 0.5f), 4);
        }
    }
}

unsigned pc_letters_texture(void)
{
    enum { W = PC_FONT_W * K, H = PC_FONT_H * K };
    uint64_t now;
    uint8_t* pixels;
    Work* w;
    if (!changed) {
        return texture;
    }
    changed = 0;
    now = pc_texpack_hash(PC_FONT_X, 0, PC_FONT_W / 4, PC_FONT_H);
    if (now == hash) {
        return texture;
    }
    hash = now;
    texture = 0;
    pixels = calloc(H, W * 4);
    w = malloc(sizeof *w);
    if (pixels != NULL && w != NULL) {
        for (int cy = 0; cy < PC_FONT_H / PC_LETTER; ++cy) {
            for (int cx = 0; cx < PC_FONT_W / PC_LETTER; ++cx) {
                enlarge(w, cx, cy, pixels + cy * SIDE * W * 4 + cx * SIDE * 4, W * 4);
            }
        }
        texture = pc_gpu_backend->texture(pixels, W * 4, W, H, 0);
    }
    free(w);
    free(pixels);
    return texture;
}
