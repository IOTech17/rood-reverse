/* GL renderer self-test (VS_GL_SELFTEST=FRAME, QA): at a frame boundary,
 * the same GP0 commands go through the software GPU and the GL renderer
 * (gpu.c pc_gpu_exec), one 24x24 cell per feature, including those the
 * game rarely or never uses (the mask test); each cell is compared, then
 * the VRAM corner and the drawing state are restored. Logs one line per
 * case and a summary ("gl selftest: N/M cases match").
 *
 * The corner (768,384)-(1023,511): the test textures and CLUTs at its top
 * left (texture page x 768, y 256), the cells from (800,400). */
#include "pc_gl.h"
#include "pc_gpu.h"
#include "pc_gpu_gl.h"
#include "pc_platform.h"

#include <stdlib.h>
#include <string.h>

#define RX 768
#define RY 384
#define RW 256
#define RH 128
#define OX 800 /* drawing offset: the cells' origin */
#define OY 400
#define CELL 24
#define COLS 9

static uint32_t cmd[256];
static int n;

static void put(uint32_t w) { cmd[n++] = w; }
static uint32_t xy(int x, int y) { return ((uint32_t)(y & 0xFFFF) << 16) | (uint32_t)(x & 0xFFFF); }
static void run(void)
{
    pc_gpu_exec(cmd, n);
    n = 0;
}

static int cellX(int i) { return (i % COLS) * CELL + 2; }
static int cellY(int i) { return (i / COLS) * CELL + 2; }

/* Texture page word (E1 / the second UV word): page (768, 256), blend, depth. */
static uint32_t tpage(int blend, int depth) { return 12u | (1u << 4) | ((uint32_t)blend << 5) | ((uint32_t)depth << 7); }
static uint32_t clut(int x, int y) { return (uint32_t)(x / 16) | ((uint32_t)y << 6); }
#define CLUT4 clut(RX, RY)
#define CLUT8 clut(RX, RY + 1)
/* Texture origins in the page (u, v): 4-bit at word 0, 8-bit at word 8,
 * 15-bit at word 16; v 132 = VRAM row 388. */
#define U4 0
#define U8 16
#define U15 16
#define V0 132

static void textures(void)
{
    uint16_t clut4[16], clut8[256], tex4[4 * 16], tex8[8 * 16], tex15[16 * 16];
    int i, x, y;
    for (i = 0; i < 16; ++i) {
        clut4[i] = (uint16_t)((i * 2) | ((31 - i * 2) << 5) | ((i * 3 % 32) << 10) | (i >= 12 ? 0x8000 : 0));
    }
    clut4[0] = 0; /* transparent */
    for (i = 0; i < 256; ++i) {
        clut8[i] = (uint16_t)((i % 32) | ((i / 8 % 32) << 5) | (((255 - i) / 8) << 10) | (i % 5 == 0 ? 0x8000 : 0));
    }
    clut8[0] = 0;
    for (y = 0; y < 16; ++y) {
        for (x = 0; x < 4; ++x) {
            int a = (x * 4 + y) & 15, b = (x * 4 + y + 1) & 15, c = (x * 4 + 2 * y) & 15, d = (y + 3 * x) & 15;
            tex4[y * 4 + x] = (uint16_t)(a | (b << 4) | (c << 8) | (d << 12));
        }
        for (x = 0; x < 8; ++x) {
            tex8[y * 8 + x] = (uint16_t)(((x * 32 + y * 7) & 255) | (((x * 32 + y * 7 + 13) & 255) << 8));
        }
        for (x = 0; x < 16; ++x) {
            uint16_t c = (uint16_t)((x * 2) | ((y * 2) << 5) | (((x + y) % 32) << 10));
            if ((x + y) % 7 == 0) {
                c = 0; /* transparent */
            } else if (x >= 8) {
                c |= 0x8000; /* semi-transparent texels on the right half */
            }
            tex15[y * 16 + x] = c;
        }
    }
    pc_gpu_load(RX, RY, 16, 1, clut4);
    pc_gpu_load(RX, RY + 1, 256, 1, clut8);
    pc_gpu_load(RX, RY + 4, 4, 16, tex4);
    pc_gpu_load(RX + 8, RY + 4, 8, 16, tex8);
    pc_gpu_load(RX + 16, RY + 4, 16, 16, tex15);
}

/* A textured quad (op 0x2C family) of 20x20 at cell i from (u, v). */
static void tex_quad(int op, int i, uint32_t colour, uint32_t page, uint32_t cl, int u, int v)
{
    int x = cellX(i), y = cellY(i);
    put(((uint32_t)op << 24) | colour);
    put(xy(x, y));
    put((cl << 16) | (uint32_t)(u | (v << 8)));
    put(xy(x + 20, y));
    put((page << 16) | (uint32_t)((u + 15) | (v << 8)));
    put(xy(x, y + 20));
    put((uint32_t)(u | ((v + 15) << 8)));
    put(xy(x + 20, y + 20));
    put((uint32_t)((u + 15) | ((v + 15) << 8)));
}

static void rect(int op, int i, int dx, int dy, int w, int h, uint32_t colour)
{
    put(((uint32_t)op << 24) | colour);
    put(xy(cellX(i) + dx, cellY(i) + dy));
    put(xy(w, h));
}

static const char* const names[] = { "flat triangle", "shaded triangle", "shaded quad", "4-bit sprite raw",
    "4-bit quad modulated", "8-bit quad modulated", "15-bit quad raw", "semi 0 untextured", "semi 1 untextured",
    "semi 2 untextured", "semi 3 untextured", "semi 0 textured", "semi 1 textured", "semi 2 textured",
    "semi 3 textured", "texture window", "shaded polyline", "mask test", "mask test, semi", "mask set+test",
    "8x8 and 1x1 sprites", "flat rectangle", "shaded textured triangle", "clipped triangle", "drawn VRAM (source)",
    "drawn VRAM read back" };
enum { CASES = (int)(sizeof names / sizeof names[0]) };

static void draw_cases(void)
{
    int i, k;
    /* Environment: page, clip to the cells' area, offset, no window, no mask. */
    put(0xE1000000 | tpage(0, 0));
    put(0xE2000000);
    put(0xE3000000 | OX | (OY << 10));
    put(0xE4000000 | (RX + RW - 1) | ((RY + RH - 1) << 10));
    put(0xE5000000 | OX | (OY << 11));
    put(0xE6000000);
    run();
    /* A background with a gradient in every cell (for the blends). */
    put(0x02404040);
    put(xy(OX, OY));
    put(xy(RX + RW - OX, RY + RH - OY));
    run();
    for (i = 0; i < CASES; ++i) {
        put(0x38000000 | 0x203050);
        put(xy(cellX(i) - 2, cellY(i) - 2));
        put(0x80A060);
        put(xy(cellX(i) + 22, cellY(i) - 2));
        put(0x2070C0);
        put(xy(cellX(i) - 2, cellY(i) + 22));
        put(0xC0C0C0);
        put(xy(cellX(i) + 22, cellY(i) + 22));
        run();
    }
    i = 0; /* flat triangle */
    put(0x2000C0FF);
    put(xy(cellX(i), cellY(i)));
    put(xy(cellX(i) + 19, cellY(i) + 5));
    put(xy(cellX(i) + 7, cellY(i) + 20));
    run();
    i = 1; /* shaded triangle */
    put(0x300000FF);
    put(xy(cellX(i), cellY(i) + 20));
    put(0x00FF00);
    put(xy(cellX(i) + 10, cellY(i)));
    put(0xFF0000);
    put(xy(cellX(i) + 20, cellY(i) + 17));
    run();
    i = 2; /* shaded quad */
    put(0x38FF00FF);
    put(xy(cellX(i), cellY(i)));
    put(0x00FFFF);
    put(xy(cellX(i) + 20, cellY(i) + 3));
    put(0xFFFF00);
    put(xy(cellX(i) + 2, cellY(i) + 20));
    put(0x202020);
    put(xy(cellX(i) + 18, cellY(i) + 19));
    run();
    i = 3; /* 4-bit 16x16 sprite, raw */
    put(0xE1000000 | tpage(0, 0));
    put(0x7D000000);
    put(xy(cellX(i), cellY(i)));
    put((CLUT4 << 16) | (U4 | (V0 << 8)));
    run();
    tex_quad(0x2C, 4, 0x806040, tpage(0, 0), CLUT4, U4, V0);
    tex_quad(0x2C, 5, 0x60A0FF, tpage(0, 1), CLUT8, U8, V0);
    tex_quad(0x2D, 6, 0x808080, tpage(0, 2), 0, U15, V0);
    run();
    for (k = 0; k < 4; ++k) { /* untextured semi-transparency, modes 0-3 */
        put(0xE1000000 | tpage(k, 0));
        rect(0x62, 7 + k, 2, 2, 16, 16, 0x80C040);
        run();
    }
    for (k = 0; k < 4; ++k) { /* textured: only the texels with bit 15 */
        tex_quad(0x2E, 11 + k, 0x808080, tpage(k, 2), 0, U15, V0);
        run();
    }
    i = 15; /* texture window: 8-texel tiles from offset 1 */
    put(0xE2000000 | 1 | (1 << 5) | (1 << 10) | (0 << 15));
    put(0xE1000000 | tpage(0, 0));
    put(0x65000000 | 0x808080);
    put(xy(cellX(i), cellY(i)));
    put((CLUT4 << 16) | (U4 | (V0 << 8)));
    put(xy(20, 20));
    put(0xE2000000);
    run();
    i = 16; /* shaded polyline */
    put(0x58FF0000);
    put(xy(cellX(i), cellY(i)));
    put(0x00FF00);
    put(xy(cellX(i) + 19, cellY(i) + 4));
    put(0x0000FF);
    put(xy(cellX(i) + 3, cellY(i) + 12));
    put(0xFFFFFF);
    put(xy(cellX(i) + 18, cellY(i) + 19));
    put(0x55555555);
    run();
    i = 17; /* mask test: a masked square, then a rectangle over it */
    put(0xE6000001);
    rect(0x60, i, 4, 4, 10, 10, 0x0000FF);
    put(0xE6000002);
    rect(0x60, i, 0, 0, 20, 20, 0x00FF00);
    put(0xE6000000);
    run();
    i = 18; /* mask test with a blend */
    put(0xE6000001);
    rect(0x60, i, 6, 0, 8, 20, 0x0000FF);
    put(0xE6000002);
    put(0xE1000000 | tpage(1, 0));
    rect(0x62, i, 0, 4, 20, 12, 0xC04000);
    put(0xE6000000);
    run();
    i = 19; /* set and test: the first rectangle protects itself from the second */
    put(0xE6000003);
    rect(0x60, i, 0, 0, 14, 14, 0x00FFFF);
    rect(0x60, i, 6, 6, 14, 14, 0xFF00FF);
    put(0xE6000000);
    run();
    i = 20; /* 8x8 and 1x1 sprites */
    put(0xE1000000 | tpage(0, 1));
    put(0x75808080);
    put(xy(cellX(i), cellY(i)));
    put((CLUT8 << 16) | (U8 | (V0 << 8)));
    for (k = 0; k < 6; ++k) {
        put(0x68000000 | (uint32_t)(0x30 * k) | 0xFF0000);
        put(xy(cellX(i) + 10 + k, cellY(i) + 12 + k));
    }
    run();
    rect(0x60, 21, 3, 5, 15, 9, 0x2080FF);
    run();
    i = 22; /* shaded textured triangle (8-bit) */
    put(0xE1000000 | tpage(0, 1));
    put(0x34FF8040);
    put(xy(cellX(i), cellY(i)));
    put((CLUT8 << 16) | (U8 | (V0 << 8)));
    put(0x40FF80);
    put(xy(cellX(i) + 20, cellY(i) + 4));
    put((tpage(0, 1) << 16) | ((U8 + 15) | (V0 << 8)));
    put(0x8040FF);
    put(xy(cellX(i) + 6, cellY(i) + 20));
    put((U8 + 4) | ((V0 + 15) << 8));
    run();
    i = 23; /* clipped: a large triangle past the drawing area's right edge */
    put(0x20FF8000);
    put(xy(cellX(i), cellY(i)));
    put(xy(cellX(i) + 300, cellY(i) + 2));
    put(xy(cellX(i) + 5, cellY(i) + 20));
    run();
    i = 24; /* render to texture: a shaded quad, then a 15-bit sprite reading it */
    put(0x38FF0000);
    put(xy(cellX(i), cellY(i)));
    put(0x00FF00);
    put(xy(cellX(i) + 20, cellY(i)));
    put(0x0000FF);
    put(xy(cellX(i), cellY(i) + 20));
    put(0xFFFFFF);
    put(xy(cellX(i) + 20, cellY(i) + 20));
    run();
    put(0xE1000000 | tpage(0, 2));
    put(0x65808080);
    put(xy(cellX(25), cellY(25)));
    put((uint32_t)((OX + cellX(24) - RX) | ((OY + cellY(24) - 256) << 8)));
    put(xy(20, 20));
    run();
}

static int expand(int c5) { return (c5 << 3) | (c5 >> 2); }

void pc_gpu_selftest(void)
{
    uint16_t* saved = malloc(sizeof(uint16_t) * RW * RH);
    void* state = malloc(pc_gpu_state_size());
    uint8_t* gl = NULL;
    unsigned fbo;
    int s, i, ok = 0;
    if (saved == NULL || state == NULL || !pc_gpu_gl_on) {
        free(saved);
        free(state);
        return;
    }
    pc_gpu_store(RX, RY, RW, RH, saved);
    pc_gpu_state_get(state);
    put(0xE6000000); /* the uploads below ignore no pixel */
    run();
    textures();
    draw_cases();
    pc_gpu_gl_finish(&fbo, &s);
    gl = malloc((size_t)RW * s * RH * s * 4);
    if (gl != NULL) {
        gl_BindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)fbo);
        gl_PixelStorei(GL_PACK_ALIGNMENT, 1);
        gl_ReadPixels(RX * s, RY * s, RW * s, RH * s, GL_RGBA, GL_UNSIGNED_BYTE, gl);
        gl_BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        for (i = 0; i < CASES; ++i) {
            int bad = 0, maskBad = 0, maxDiff = 0, x, y;
            for (y = cellY(i) - 2; y < cellY(i) + 22; ++y) {
                for (x = cellX(i) - 2; x < cellX(i) + 22; ++x) {
                    int vx = OX + x, vy = OY + y;
                    uint16_t p = pc_vram[vy][vx];
                    /* The GL pixel at this native pixel's centre. */
                    const uint8_t* q
                        = gl + (((size_t)((vy - RY) * s + s / 2) * RW * s) + (size_t)((vx - RX) * s + s / 2)) * 4;
                    int d0 = abs(expand(p & 31) - q[0]), d1 = abs(expand((p >> 5) & 31) - q[1]);
                    int d2 = abs(expand((p >> 10) & 31) - q[2]);
                    int d = d0 > d1 ? (d0 > d2 ? d0 : d2) : (d1 > d2 ? d1 : d2);
                    maxDiff = d > maxDiff ? d : maxDiff;
                    bad += d > 8;
                    maskBad += ((p >> 15) & 1) != (q[3] >= 128);
                }
            }
            ok += bad == 0 && maskBad == 0;
            pc_log("gl selftest: %-22s %s (%d pixels off by more than 8, %d mask bits, largest %d)", names[i],
                bad == 0 && maskBad == 0 ? "ok" : "DIFFERS", bad, maskBad, maxDiff);
        }
        pc_log("gl selftest: %d/%d cases match (scale %d)", ok, CASES, s);
    }
    pc_gpu_state_set(state);
    pc_gpu_load(RX, RY, RW, RH, saved); /* the VRAM corner, in both renderers */
    free(gl);
    free(saved);
    free(state);
}
