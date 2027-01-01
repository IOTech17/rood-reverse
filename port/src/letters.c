/* --smooth-text: see pc_letters.h. */
#include <SDL3/SDL.h>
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
    LARGEST = 24,                /* a caption, texels */
    WIDE = LARGEST * K + 2 * MARGIN,
    PITCH = PC_FONT_W * K * 4,   /* the texture's rows, bytes */
    FONTS = 8,
    STATUS = 96                  /* characters of the status display */
};

PC_HOST int pc_letters_on;
static PC_HOST int changed = 1;
static PC_HOST struct {
    uint8_t u, v, w, h;
    int fresh; /* still what the VRAM holds */
    uint64_t hash;
    unsigned texture;
} status[STATUS];
static PC_HOST struct {
    uint64_t hash;
    unsigned texture;
} made[FONTS]; /* some parts of the game load another font there */
static PC_HOST int current, nextFont;
static PC_HOST int madeNow; /* characters of the status display made in this picture */
static PC_HOST SDL_Thread* maker;
static PC_HOST uint16_t (*font)[PC_FONT_W / 4]; /* the VRAM's when it was begun */
static PC_HOST uint8_t* pixels;

typedef float Field[WIDE][WIDE];
typedef struct {
    int w, h; /* texels */
    float texels[LARGEST][LARGEST]; /* 0..1 */
    Field level, xx, yy, xy, along, most;
} Work;

void pc_letters_dirty(int x0, int y0, int x1, int y1)
{
    changed |= x0 < PC_FONT_X + PC_FONT_W / 4 && x1 >= PC_FONT_X && y0 < PC_FONT_H && y1 >= 0;
    if (x0 < PC_STATUS_X + 64 && x1 >= PC_STATUS_X && y0 < 256) {
        for (int i = 0; i < STATUS; ++i) {
            status[i].fresh = 0;
        }
    }
}

static float texel(const Work* w, int x, int y)
{
    return x < 0 || y < 0 || x >= w->w || y >= w->h ? 0.0f : w->texels[y][x];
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
static void enlarge(Work* w, uint8_t* out, int pitch)
{
    int across = w->w * K + 2 * MARGIN, down = w->h * K + 2 * MARGIN;
    for (int y = 0; y < down; ++y) {
        for (int x = 0; x < across; ++x) {
            float fx = ((float)(x - MARGIN) + 0.5f) / K - 0.5f, fy = ((float)(y - MARGIN) + 0.5f) / K - 0.5f;
            int ix = (int)floorf(fx), iy = (int)floorf(fy);
            float tx = fx - (float)ix, ty = fy - (float)iy;
            w->level[y][x] = (texel(w, ix, iy) * (1 - tx) + texel(w, ix + 1, iy) * tx) * (1 - ty)
                + (texel(w, ix, iy + 1) * (1 - tx) + texel(w, ix + 1, iy + 1) * tx) * ty;
        }
    }
    for (int y = 0; y < down; ++y) {
        for (int x = 0; x < across; ++x) {
            float gx = at(w->level, x + K / 2, y) - at(w->level, x - K / 2, y);
            float gy = at(w->level, x, y + K / 2) - at(w->level, x, y - K / 2);
            w->xx[y][x] = gx * gx;
            w->yy[y][x] = gy * gy;
            w->xy[y][x] = gx * gy;
        }
    }
    for (int y = 0; y < down; ++y) {
        for (int x = 0; x < across; ++x) {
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
    for (int y = 0; y < down; ++y) { /* the stroke's level: the highest within a texel */
        for (int x = 0; x < across; ++x) {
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
    for (int y = 0; y < w->h * K; ++y) {
        for (int x = 0; x < w->w * K; ++x) {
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

static void finish(void)
{
    SDL_WaitThread(maker, NULL);
    maker = NULL;
    if (pixels != NULL) {
        made[current].texture = pc_gpu_backend->texture(pixels, PITCH, PC_FONT_W * K, PC_FONT_H * K, 0);
        free(pixels);
        pixels = NULL;
    }
}

/* A font is made on a thread of its own (0.3 s) once it is in the VRAM, long
 * before its first letter is drawn; one drawn sooner waits for it. */
static int make(void* unused)
{
    Work* w = malloc(sizeof *w);
    (void)unused;
    for (int cy = 0; w != NULL && pixels != NULL && cy < PC_FONT_H / PC_LETTER; ++cy) {
        for (int cx = 0; cx < PC_FONT_W / PC_LETTER; ++cx) {
            w->w = w->h = PC_LETTER;
            for (int i = 0; i < PC_LETTER * PC_LETTER; ++i) {
                int x = i % PC_LETTER, y = i / PC_LETTER, u = cx * PC_LETTER + x;
                w->texels[y][x] = (float)(font[cy * PC_LETTER + y][u / 4] >> (u % 4 * 4) & 15) / 15.0f;
            }
            enlarge(w, pixels + cy * SIDE * PITCH + cx * SIDE * 4, PITCH);
        }
    }
    free(w);
    return 0;
}

void pc_letters_prepare(void)
{
    uint64_t now;
    madeNow = 0;
    if (maker != NULL) {
        if (SDL_GetThreadState(maker) != SDL_THREAD_COMPLETE) {
            return;
        }
        finish(); /* now, not at its first letter: the next font waits for it */
    }
    if (!changed) {
        return;
    }
    changed = 0;
    now = pc_texpack_hash(PC_FONT_X, 0, PC_FONT_W / 4, PC_FONT_H);
    for (current = 0; current < FONTS; ++current) {
        if (made[current].hash == now) {
            return;
        }
    }
    current = nextFont;
    nextFont = (nextFont + 1) % FONTS;
    made[current].hash = now;
    made[current].texture = 0;
    if (font == NULL && (font = malloc(PC_FONT_H * sizeof *font)) == NULL) {
        return;
    }
    for (int y = 0; y < PC_FONT_H; ++y) {
        memcpy(font[y], &pc_vram[y][PC_FONT_X], sizeof font[y]);
    }
    pixels = calloc(PC_FONT_H * K, PITCH);
    maker = SDL_CreateThread(make, "letters", NULL);
    if (maker == NULL) {
        make(NULL);
    }
}

unsigned pc_letters_texture(void)
{
    if (changed && maker != NULL) {
        finish(); /* another font already */
    }
    pc_letters_prepare();
    if (maker != NULL && SDL_GetThreadState(maker) != SDL_THREAD_COMPLETE) {
        pc_log("smooth text: the picture waits for the font");
    }
    finish();
    return made[current].texture;
}

/* Its colours are a ramp: 0 nothing, 1 the dark outline, above it the ink.
 * The shape and the ink are enlarged each on its own. */
unsigned pc_letters_status(int u, int v, int w, int h)
{
    int i = 0, x0 = PC_STATUS_X + u / 4, most = 2;
    uint64_t now;
    uint8_t *shape, *ink;
    Work* work;
    if (w > LARGEST || h > LARGEST) {
        return 0;
    }
    while (i < STATUS && status[i].w != 0
        && (status[i].u != u || status[i].v != v || status[i].w != w || status[i].h != h)) {
        ++i;
    }
    if (i == STATUS || status[i].fresh) {
        return i == STATUS ? 0 : status[i].texture;
    }
    now = pc_texpack_hash(x0, v, (u + w - 1) / 4 - u / 4 + 1, h);
    status[i].fresh = 1;
    if (status[i].w != 0 && status[i].hash == now) {
        return status[i].texture;
    }
    /* Each takes 2 or 3 ms. All of them come at once when the display first
     * shows, in the dark: the rest stay as the game has them for a few pictures. */
    if (++madeNow > 2) {
        status[i].fresh = 0;
        return 0;
    }
    status[i].u = (uint8_t)u;
    status[i].v = (uint8_t)v;
    status[i].w = (uint8_t)w;
    status[i].h = (uint8_t)h;
    status[i].hash = now;
    status[i].texture = 0;
    work = malloc(sizeof *work);
    shape = malloc((size_t)(w * h * K * K * 4));
    ink = malloc((size_t)(w * h * K * K * 4));
    if (work != NULL && shape != NULL && ink != NULL) {
        work->w = w;
        work->h = h;
        for (int pass = 0; pass < 3; ++pass) { /* the brightest, the shape, the ink */
            for (int j = 0; j < w * h; ++j) {
                int x = u + j % w, level = pc_vram[v + j / w][PC_STATUS_X + x / 4] >> (x % 4 * 4) & 15;
                if (pass == 0) {
                    most = level > most ? level : most;
                } else {
                    work->texels[j / w][j % w] = pass == 1 ? level > 0 : fmaxf((float)(level - 1) / (float)(most - 1), 0.0f);
                }
            }
            if (pass > 0) {
                enlarge(work, pass == 1 ? shape : ink, w * K * 4);
            }
        }
        for (int j = 0; j < w * h * K * K; ++j) { /* red: the level, green: the shape */
            shape[j * 4] = (uint8_t)((255 + ink[j * 4] * (most - 1)) / 15);
        }
        status[i].texture = pc_gpu_backend->texture(shape, w * K * 4, w * K, h * K, 0);
    }
    free(work);
    free(shape);
    free(ink);
    return status[i].texture;
}
