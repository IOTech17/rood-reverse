/* Software PS1 GPU: GP0 command interpreter and rasterizer.
 *
 * Reference for the hardware behaviour: psx-spx, "GPU Render Polygon / Line /
 * Rectangle Commands", "GPU Rendering Attributes", "GPU Memory Transfer
 * Commands". Summary of the rules implemented here:
 *
 *  - VRAM is 1024x512 pixels of 15-bit BGR555 colour + 1 mask bit (bit 15).
 *  - Vertex coordinates are signed 11-bit; the drawing offset (E5) is added
 *    and the result is clipped to the drawing area (E3/E4).
 *  - Polygons are drawn as triangles (a quad is v0v1v2 + v1v2v3). Pixels on
 *    the right and bottom edges are not drawn. Polygons larger than 1023x511
 *    are rejected, as on hardware.
 *  - Texturing is affine (no perspective correction) from a 256x256 texture
 *    page in 4-bit or 8-bit palette mode (palette = CLUT row in VRAM) or
 *    direct 15-bit mode. Texel 0x0000 is transparent. Colour modulation is
 *    texel * vertex colour / 128.
 *  - Semi-transparency (4 blend modes) applies to untextured semi-transparent
 *    primitives, and to textured ones only for texels with bit 15 set.
 *  - Mask bit: E6 can force bit 15 on written pixels and/or protect pixels
 *    whose bit 15 is already set.
 *  - Dithering (E1 bit 9) applies to shaded / modulated primitives.
 */
#include "pc_gpu.h"
#include "pc_gpu_backend.h"
#include "pc_gpu_gl.h"
#include "pc_gte.h"
#include "pc_hud.h"
#include "pc_platform.h"
#include "pc_steady.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint16_t pc_vram[PC_VRAM_H][PC_VRAM_W];
PcDisplay pc_display;

/* Rendering state set by the E1-E6 environment commands. */
static struct {
    int texPageX, texPageY;   /* texture page base in VRAM pixels */
    int texDepth;             /* 0: 4-bit CLUT, 1: 8-bit CLUT, 2: 15-bit direct */
    int blendMode;            /* semi-transparency mode 0-3 */
    int dither;
    int drawToDisplay;        /* unused: we never skip display lines */
    int texWinMaskX, texWinMaskY, texWinOffX, texWinOffY; /* in 8-pixel units */
    int clipX0, clipY0, clipX1, clipY1; /* inclusive drawing area */
    int offsetX, offsetY;
    int setMask, checkMask;
} st;

/* The drawing state, saved and restored around the GL self-test. */
size_t pc_gpu_state_size(void) { return sizeof st; }
void pc_gpu_state_get(void* out) { memcpy(out, &st, sizeof st); }
void pc_gpu_state_set(const void* in) { memcpy(&st, in, sizeof st); }

/* Attributes of the primitive being drawn. */
typedef struct {
    int textured, raw, semi, gouraud;
    int clutX, clutY;
    const uint32_t* src; /* its first command word: the editor's pixel pick */
} PrimInfo;

typedef PcGlVertex Vertex; /* the same for the OpenGL renderer */

PC_HOST int pc_gpu_dither_enabled = 0; /* see pc_gpu.h */
PC_HOST int pc_gpu_skip_pixels = 0;    /* see pc_gpu.h */
PC_HOST uintptr_t* pc_gpu_pick = NULL;  /* see pc_gpu.h */

/* Editor wireframe (pc_gpu.h): the edges drawn since the last shown frame,
 * and those of the shown frame (display coordinates). 5 shorts an edge:
 * x0, y0, x1, y1, kind. Heap, outside save states. */
PC_HOST int pc_gpu_wire_on = 0;
static PC_HOST int16_t* wireAll;
static PC_HOST int wireAllN, wireAllCap;
/* The game draws a frame into one buffer while the other is shown: a
 * frame's edges can come before the frame shown before it. */
static PC_HOST int16_t* wirePrev;
static PC_HOST int wirePrevN, wirePrevCap;
static PC_HOST int16_t* wireShown;
static PC_HOST int wireShownN, wireShownCap;
#define WIRE_MAX 200000

static void wire_edge(int x0, int y0, int x1, int y1, int kind)
{
    int16_t* e;
    if (wireAllN == wireAllCap) {
        int cap = wireAllCap ? wireAllCap * 2 : 4096;
        int16_t* n;
        if (cap > WIRE_MAX) {
            return;
        }
        n = realloc(wireAll, (size_t)cap * 5 * sizeof *n);
        if (n == NULL) {
            return;
        }
        wireAll = n;
        wireAllCap = cap;
    }
    e = wireAll + wireAllN++ * 5;
    e[0] = (int16_t)x0;
    e[1] = (int16_t)y0;
    e[2] = (int16_t)x1;
    e[3] = (int16_t)y1;
    e[4] = (int16_t)kind;
}

static void wire_triangle(const Vertex* a, const Vertex* b, const Vertex* c, int kind)
{
    if (pc_gpu_wire_on) {
        wire_edge(a->x, a->y, b->x, b->y, kind);
        wire_edge(b->x, b->y, c->x, c->y, kind);
        wire_edge(c->x, c->y, a->x, a->y, kind);
    }
}

void pc_gpu_wire_frame(void)
{
    int i, x0 = pc_display.x, y0 = pc_display.y, x1 = x0 + pc_display.w, y1 = y0 + pc_display.h;
    int total = wirePrevN + wireAllN;
    if (wireShownCap < total) {
        int16_t* n = realloc(wireShown, (size_t)total * 5 * sizeof *n);
        if (n == NULL) {
            wireAllN = wirePrevN = 0;
            return;
        }
        wireShown = n;
        wireShownCap = total;
    }
    wireShownN = 0;
    for (i = 0; i < total; ++i) {
        const int16_t* e = i < wirePrevN ? wirePrev + i * 5 : wireAll + (i - wirePrevN) * 5;
        int16_t* o;
        int minX = e[0] < e[2] ? e[0] : e[2], maxX = e[0] < e[2] ? e[2] : e[0];
        int minY = e[1] < e[3] ? e[1] : e[3], maxY = e[1] < e[3] ? e[3] : e[1];
        if (maxX < x0 || minX >= x1 || maxY < y0 || minY >= y1) {
            continue; /* drawn elsewhere (an off-screen effect, the other buffer) */
        }
        o = wireShown + wireShownN++ * 5;
        o[0] = (int16_t)(e[0] - x0);
        o[1] = (int16_t)(e[1] - y0);
        o[2] = (int16_t)(e[2] - x0);
        o[3] = (int16_t)(e[3] - y0);
        o[4] = e[4];
    }
    /* this interval's edges become the previous ones (swap the buffers) */
    {
        int16_t* t = wirePrev;
        int tc = wirePrevCap;
        wirePrev = wireAll;
        wirePrevN = wireAllN;
        wirePrevCap = wireAllCap;
        wireAll = t;
        wireAllCap = tc;
        wireAllN = 0;
    }
}

const int16_t* pc_gpu_wire_edges(int* count)
{
    *count = pc_gpu_wire_on ? wireShownN : 0;
    return wireShown;
}

static void pick_mark(int x, int y, int w, int h, uintptr_t what)
{
    int i, j;
    if (pc_gpu_pick == NULL) {
        return;
    }
    for (j = 0; j < h; ++j) {
        for (i = 0; i < w; ++i) {
            pc_gpu_pick[((y + j) & (PC_VRAM_H - 1)) * PC_VRAM_W + ((x + i) & (PC_VRAM_W - 1))] = what;
        }
    }
}

/* Fast mode check: 16x16-pixel VRAM tiles where drawing was skipped since
 * the last fill or upload covering them. A read of such a tile by the game
 * (StoreImage, MoveImage) means its logic or picture may see pixels that
 * were never drawn: logged, so a fast run can be trusted only without it. */
#define TILE 16
static PC_HOST unsigned char skippedTiles[PC_VRAM_H / TILE][PC_VRAM_W / TILE];
static PC_HOST int skippedReads;

static void mark_skipped(int x0, int y0, int x1, int y1)
{
    int tx, ty;
    for (ty = (y0 & (PC_VRAM_H - 1)) / TILE; ty <= (y1 & (PC_VRAM_H - 1)) / TILE; ++ty) {
        for (tx = (x0 & (PC_VRAM_W - 1)) / TILE; tx <= (x1 & (PC_VRAM_W - 1)) / TILE; ++tx) {
            skippedTiles[ty][tx] = 1;
        }
    }
}

/* Clears the tiles fully inside a fill or upload. */
static void clear_skipped(int x, int y, int w, int h)
{
    int tx, ty;
    if (x < 0 || y < 0 || x + w > PC_VRAM_W || y + h > PC_VRAM_H) {
        return; /* wrapping transfers: keep the marks (rare) */
    }
    for (ty = (y + TILE - 1) / TILE; ty < (y + h) / TILE; ++ty) {
        for (tx = (x + TILE - 1) / TILE; tx < (x + w) / TILE; ++tx) {
            skippedTiles[ty][tx] = 0;
        }
    }
}

static void check_skipped_read(int x, int y, int w, int h, const char* what)
{
    int tx, ty;
    if (w <= 0 || h <= 0) {
        return;
    }
    for (ty = (y & (PC_VRAM_H - 1)) / TILE; ty <= ((y + h - 1) & (PC_VRAM_H - 1)) / TILE; ++ty) {
        for (tx = (x & (PC_VRAM_W - 1)) / TILE; tx <= ((x + w - 1) & (PC_VRAM_W - 1)) / TILE;
             ++tx) {
            if (skippedTiles[ty][tx]) {
                if (skippedReads++ < 20) {
                    pc_log("fast mode: %s reads VRAM %d,%d %dx%d where drawing was skipped "
                           "(this run may differ from a normal one)", what, x, y, w, h);
                }
                return;
            }
        }
    }
}
/* HUD parts (pc_hud.h): where each one's packets start this frame. */
PC_HOST int pc_hud_on;
PC_HOST int pc_hud_x = -1;
static PC_HOST struct {
    uintptr_t from;
    int x;
} hudMarks[256];
static PC_HOST int hudCount;
static PC_HOST int hudAt = -1, hudPart; /* the part of the command being drawn */

void pc_hud(const void* nextPrim, int x)
{
    if (!pc_hud_on) {
        static PC_HOST int last = -1;
        if (!pc_between_on || (x == last && hudCount > 0)) {
            return;
        }
        last = x;
    } else if (x == pc_hud_x) {
        return;
    }
    if (hudCount == (int)(sizeof hudMarks / sizeof hudMarks[0])) {
        x = -1; /* full: the last mark ends the parts */
        --hudCount;
    }
    hudMarks[hudCount].from = (uintptr_t)nextPrim;
    hudMarks[hudCount++].x = x;
    if (pc_hud_on) {
        pc_hud_x = x;
    }
}

/* The screen blur's packets this frame. The game lays a drawing of the scene
 * over the picture three times, two PS1 pixels apart: finer pixels show three
 * outlines. The renderer draws them as one smooth blur instead. */
static PC_HOST uintptr_t blurFrom, blurTo;
static PC_HOST int blurDrawn;

void pc_gpu_blur(const void* from, const void* to)
{
    blurFrom = (uintptr_t)from;
    blurTo = (uintptr_t)to;
    blurDrawn = 0;
}

void pc_hud_drawn(void)
{
    blurFrom = blurTo = 0;
    hudCount = 0;
    pc_hud_x = -1;
}

int pc_hud_flat; /* the game's own (in save states) */

void pc_picture_shape(int* w, int* h)
{
    int flat = pc_hud_on && (pc_hud_flat || pc_display.rgb24);
    *w = flat ? 4 : pc_aspect_w;
    *h = flat ? 3 : pc_aspect_h;
}

/* Where the picture goes in a window of winW x winH pixels: as large as its
 * shape allows, in the middle. A bar of a pixel or two would only be the
 * window's size rounded: the picture takes it. */
void pc_picture_area(int winW, int winH, int* x, int* y, int* w, int* h)
{
    int shapeW, shapeH;
    pc_picture_shape(&shapeW, &shapeH);
    *w = winW;
    *h = winH;
    if (winW * shapeH > winH * shapeW) {
        *w = (winH * shapeW + shapeH / 2) / shapeH; /* bars at the sides */
    } else {
        *h = (winW * shapeH + shapeW / 2) / shapeW; /* above and below */
    }
    *w = winW - *w <= 2 ? winW : *w;
    *h = winH - *h <= 2 ? winH : *h;
    *x = (winW - *w) / 2;
    *y = (winH - *h) / 2;
}

int pc_hud_edge(int x, int at)
{
    return pc_hud_on ? at + (x - at) * 4 * pc_aspect_h / (3 * pc_aspect_w) : x;
}

int pc_hud_unsqueeze(int x, int at)
{
    int wide = at + (x - at) * 3 * pc_aspect_w / (4 * pc_aspect_h);
    return !pc_hud_on ? x : wide < 0 ? 0 : wide > 320 ? 320 : wide;
}

/* A part's upright flat bar, unless in the part's own window: sides at the
 * picture's edges stay there. */
static void hud_span(PcGlPrim* g)
{
    if (g->hud && st.clipX1 - st.clipX0 >= 319) {
        g->hudSpan = 1;
        g->spanX0 = st.offsetX;
        g->clipX0 = st.clipX0;
        g->clipX1 = st.clipX1;
    }
}

/* A polygon that is an upright rectangle, its texture too. */
static int is_upright(const PcGlPrim* g, const Vertex* v)
{
    return v[0].x == v[2].x && v[1].x == v[3].x && v[0].y == v[1].y && v[2].y == v[3].y
        && (!g->textured || (v[0].u == v[2].u && v[1].u == v[3].u && v[0].v == v[1].v && v[2].v == v[3].v));
}

/* A flat upright rectangle of a texture, drawn as a polygon: a piece of a
 * 2D picture. The next piece on the screen is anywhere in the texture. */
static void picture_tile(PcGlPrim* g, const Vertex* v)
{
    if (is_upright(g, v)) {
        int du = v[1].x > v[0].x ? v[1].u - v[0].u : v[0].u - v[1].u;
        int dv = v[2].y > v[0].y ? v[2].v - v[0].v : v[0].v - v[2].v;
        g->tileU = (du > 0) - (du < 0);
        g->tileV = (dv > 0) - (dv < 0);
    }
}

static int hud_part(uintptr_t command)
{
    int x = -1;
    for (int i = 0; i < hudCount && hudMarks[i].from <= command; ++i) {
        x = hudMarks[i].x;
        hudPart = i;
    }
    return x;
}
/* Render check (pc_gpu.h pc_gpu_take_display_writes). */
static PcDisplayWrites displayWrites;

/* Records a draw or upload covering VRAM [x0..x1] x [y0..y1] (inclusive)
 * if it overlaps the displayed area. */
static void note_write(int x0, int y0, int x1, int y1, int isLoad)
{
    PcDisplayWrites* w = &displayWrites;
    if (pc_gpu_gl_on) {
        pc_gpu_gl_dirty(x0, y0, x1, y1);
    }
    int dx0 = pc_display.x, dy0 = pc_display.y;
    int dx1 = dx0 + pc_display.w - 1, dy1 = dy0 + pc_display.h - 1;
    if (!pc_display.enabled || x1 < dx0 || x0 > dx1 || y1 < dy0 || y0 > dy1) {
        return;
    }
    if (isLoad) {
        ++w->loads;
        return;
    }
    if (w->draws++ == 0) {
        w->x0 = x0; w->y0 = y0; w->x1 = x1; w->y1 = y1;
    } else {
        if (x0 < w->x0) w->x0 = x0;
        if (y0 < w->y0) w->y0 = y0;
        if (x1 > w->x1) w->x1 = x1;
        if (y1 > w->y1) w->y1 = y1;
    }
}

void pc_gpu_take_display_writes(PcDisplayWrites* out)
{
    *out = displayWrites;
    memset(&displayWrites, 0, sizeof displayWrites);
}

static const int ditherTable[4][4] = {
    { -4, 0, -3, 1 },
    { 2, -2, 3, -1 },
    { -3, 1, -4, 0 },
    { 3, -1, 2, -2 },
};

void pc_gpu_reset(void)
{
    memset(&st, 0, sizeof st);
    st.clipX1 = PC_VRAM_W - 1;
    st.clipY1 = PC_VRAM_H - 1;
    memset(&pc_display, 0, sizeof pc_display);
    pc_display.w = 320;
    pc_display.h = 240;
}

/* ---- Small helpers ------------------------------------------------------ */

static int sext11(uint32_t v) { return (int)((v & 0x7FF) ^ 0x400) - 0x400; }

static int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

static uint16_t rgb24_to_15(uint32_t c)
{
    return (uint16_t)(((c >> 3) & 0x1F) | (((c >> 11) & 0x1F) << 5) | (((c >> 19) & 0x1F) << 10));
}

static void set_tpage(uint32_t v)
{
    st.texPageX = (int)(v & 0xF) * 64;
    st.texPageY = (int)((v >> 4) & 1) * 256;
    st.blendMode = (int)(v >> 5) & 3;
    st.texDepth = (int)(v >> 7) & 3;
    if (st.texDepth == 3) {
        st.texDepth = 2; /* reserved value behaves as 15-bit */
    }
    st.dither = (int)(v >> 9) & 1;
    st.drawToDisplay = (int)(v >> 10) & 1;
}

/* Reads one texel (as stored in VRAM) at texture coordinates u, v. */
static inline __attribute__((always_inline)) uint16_t fetch_texel(const PrimInfo* p, int u, int v)
{
    int x, y;
    u &= 0xFF;
    v &= 0xFF;
    /* Texture window: replaces the masked bits with the offset bits. */
    u = (u & ~(st.texWinMaskX * 8)) | ((st.texWinOffX & st.texWinMaskX) * 8);
    v = (v & ~(st.texWinMaskY * 8)) | ((st.texWinOffY & st.texWinMaskY) * 8);
    y = (st.texPageY + v) & (PC_VRAM_H - 1);
    switch (st.texDepth) {
    case 0: { /* 4 bits per pixel: 4 texels per VRAM word */
        uint16_t word = pc_vram[y][(st.texPageX + u / 4) & (PC_VRAM_W - 1)];
        int index = (word >> ((u & 3) * 4)) & 0xF;
        return pc_vram[p->clutY & (PC_VRAM_H - 1)][(p->clutX + index) & (PC_VRAM_W - 1)];
    }
    case 1: { /* 8 bits per pixel: 2 texels per VRAM word */
        uint16_t word = pc_vram[y][(st.texPageX + u / 2) & (PC_VRAM_W - 1)];
        int index = (word >> ((u & 1) * 8)) & 0xFF;
        return pc_vram[p->clutY & (PC_VRAM_H - 1)][(p->clutX + index) & (PC_VRAM_W - 1)];
    }
    default:
        x = (st.texPageX + u) & (PC_VRAM_W - 1);
        return pc_vram[y][x];
    }
}

static uint16_t blend(uint16_t back, uint16_t front)
{
    int br = back & 0x1F, bg = (back >> 5) & 0x1F, bb = (back >> 10) & 0x1F;
    int fr = front & 0x1F, fg = (front >> 5) & 0x1F, fb = (front >> 10) & 0x1F;
    int r, g, b;
    switch (st.blendMode) {
    case 0:
        r = (br + fr) >> 1;
        g = (bg + fg) >> 1;
        b = (bb + fb) >> 1;
        break;
    case 1:
        r = br + fr;
        g = bg + fg;
        b = bb + fb;
        break;
    case 2:
        r = br - fr;
        g = bg - fg;
        b = bb - fb;
        break;
    default:
        r = br + (fr >> 2);
        g = bg + (fg >> 2);
        b = bb + (fb >> 2);
        break;
    }
    r = r < 0 ? 0 : r > 31 ? 31 : r;
    g = g < 0 ? 0 : g > 31 ? 31 : g;
    b = b < 0 ? 0 : b > 31 ? 31 : b;
    return (uint16_t)(r | (g << 5) | (b << 10) | (front & 0x8000));
}

/* Writes one pixel with colour (r, g, b in 0-255) or texel, applying
 * modulation, dithering, semi-transparency and the mask bit. */
/* The primitive and the current state, for the OpenGL renderer. */
static void gl_prim(const PrimInfo* p, PcGlPrim* g)
{
    g->textured = p->textured;
    g->raw = p->raw;
    g->semi = p->semi;
    g->gouraud = p->gouraud;
    g->clutX = p->clutX;
    g->clutY = p->clutY;
    g->texPageX = st.texPageX;
    g->texPageY = st.texPageY;
    g->texDepth = st.texDepth;
    g->blendMode = st.blendMode;
    g->texWinMaskX = st.texWinMaskX;
    g->texWinMaskY = st.texWinMaskY;
    g->texWinOffX = st.texWinOffX;
    g->texWinOffY = st.texWinOffY;
    g->clipX0 = st.clipX0;
    g->clipY0 = st.clipY0;
    g->clipX1 = st.clipX1;
    g->clipY1 = st.clipY1;
    g->setMask = st.setMask;
    g->checkMask = st.checkMask;
    g->steady = g->blur = g->depth = g->upright = 0;
    g->tileU = g->tileV = 0;
    g->hud = pc_hud_on && hudAt >= 0;
    g->hudSpan = 0;
    if (g->hud) {
        g->hudAt = (float)(st.offsetX + hudAt);
        g->hudScale = 4.0f * (float)pc_aspect_h / (3.0f * (float)pc_aspect_w);
        /* cut where the PS1 cuts it: at the picture's edges, or its own window's */
        g->clipX0 = (int)floorf(g->hudAt + ((float)st.clipX0 - g->hudAt) * g->hudScale);
        g->clipX1 = (int)ceilf(g->hudAt + ((float)st.clipX1 + 1.0f - g->hudAt) * g->hudScale) - 1;
    }
}

static inline __attribute__((always_inline)) void plot(const PrimInfo* p, int x, int y, int r, int g, int b, int u, int v, int dither)
{
    uint16_t* dst;
    uint16_t out;
    int semi = p->semi;

    if (x < st.clipX0 || x > st.clipX1 || y < st.clipY0 || y > st.clipY1) {
        return;
    }
    dst = &pc_vram[y][x];
    if (st.checkMask && (*dst & 0x8000)) {
        return;
    }
    if (p->textured) {
        uint16_t t = fetch_texel(p, u, v);
        if (t == 0) {
            return; /* fully transparent texel */
        }
        semi = semi && (t & 0x8000);
        if (p->raw) {
            out = t;
        } else {
            /* Expand to 8 bits, modulate (128 = 1.0), dither, back to 5. */
            int tr = (t & 0x1F) << 3, tg = ((t >> 5) & 0x1F) << 3, tb = ((t >> 10) & 0x1F) << 3;
            int d = dither ? ditherTable[y & 3][x & 3] : 0;
            tr = clamp255((tr * r >> 7) + d);
            tg = clamp255((tg * g >> 7) + d);
            tb = clamp255((tb * b >> 7) + d);
            out = (uint16_t)((tr >> 3) | ((tg >> 3) << 5) | ((tb >> 3) << 10) | (t & 0x8000));
        }
    } else {
        int d = dither ? ditherTable[y & 3][x & 3] : 0;
        r = clamp255(r + d);
        g = clamp255(g + d);
        b = clamp255(b + d);
        out = (uint16_t)((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10));
    }
    if (semi) {
        out = blend(*dst, out);
    }
    if (st.setMask) {
        out |= 0x8000;
    }
    *dst = out;
    if (pc_gpu_pick != NULL) {
        pc_gpu_pick[y * PC_VRAM_W + x] = (uintptr_t)p->src;
    }
}

/* ---- Triangles ---------------------------------------------------------- */

/* Twice the signed area of (a, b, c); positive when counter-clockwise in
 * screen space (y down). */
static int64_t edge(const Vertex* a, const Vertex* b, int x, int y)
{
    return (int64_t)(b->x - a->x) * (y - a->y) - (int64_t)(b->y - a->y) * (x - a->x);
}

/* Top-left fill rule: pixels exactly on a right or bottom edge are skipped. */
static int is_top_left(const Vertex* a, const Vertex* b)
{
    int dx = b->x - a->x, dy = b->y - a->y;
    return (dy < 0) || (dy == 0 && dx > 0);
}

/* What the pixels of a row take from the corners: (w0 a + w1 b + w2 c) / area,
 * stepped as quotient and rest, so the same whole numbers as the division. */
typedef struct {
    int a, b, c;
    int value, rest, step, stepRest;
} Slope;

static void slope_set(Slope* s, int a, int b, int c, int s0, int s1, int s2, int area)
{
    int d = s0 * a + s1 * b + s2 * c;
    s->a = a;
    s->b = b;
    s->c = c;
    s->step = d / area;
    s->stepRest = d % area;
    if (s->stepRest < 0) {
        s->stepRest += area;
        --s->step;
    }
}

static inline void slope_start(Slope* s, int w0, int w1, int w2, int area)
{
    int n = w0 * s->a + w1 * s->b + w2 * s->c;
    s->value = n / area;
    s->rest = n % area;
}

static inline void slope_next(Slope* s, int area)
{
    s->value += s->step;
    s->rest += s->stepRest;
    if (s->rest >= area) {
        s->rest -= area;
        ++s->value;
    }
}

/* Cuts x0..x1 to where w + step * (x - from) >= least. */
static void row_cut(int w, int step, int least, int from, int* x0, int* x1)
{
    int need = least - w;
    if (step > 0) {
        int x = need > 0 ? from + (need + step - 1) / step : from;
        *x0 = x > *x0 ? x : *x0;
    } else if (need > 0) {
        *x1 = from - 1; /* outside already, and not coming back */
    } else if (step < 0) {
        int x = from + need / step;
        *x1 = x < *x1 ? x : *x1;
    }
}

/* The pixels of a triangle inside box. The size limit of draw_triangle keeps
 * all of this well inside 32 bits. */
static inline __attribute__((always_inline)) void triangle_rows(const PrimInfo* p, Vertex a, Vertex b, Vertex c,
    int area, const int* box, int dither)
{
    int s0 = b.y - c.y, s1 = c.y - a.y, s2 = a.y - b.y, minX = box[0], x, y;
    int least0 = !is_top_left(&b, &c), least1 = !is_top_left(&c, &a), least2 = !is_top_left(&a, &b);
    Slope r, g, bl, u, v;
    slope_set(&r, a.r, b.r, c.r, s0, s1, s2, area);
    slope_set(&g, a.g, b.g, c.g, s0, s1, s2, area);
    slope_set(&bl, a.b, b.b, c.b, s0, s1, s2, area);
    slope_set(&u, a.u, b.u, c.u, s0, s1, s2, area);
    slope_set(&v, a.v, b.v, c.v, s0, s1, s2, area);
    for (y = box[1]; y <= box[3]; ++y) {
        int w0 = (int)edge(&b, &c, minX, y), w1 = (int)edge(&c, &a, minX, y), w2 = (int)edge(&a, &b, minX, y);
        int x0 = minX, x1 = box[2];
        row_cut(w0, s0, least0, minX, &x0, &x1);
        row_cut(w1, s1, least1, minX, &x0, &x1);
        row_cut(w2, s2, least2, minX, &x0, &x1);
        if (x0 > x1) {
            continue;
        }
        w0 += s0 * (x0 - minX);
        w1 += s1 * (x0 - minX);
        w2 += s2 * (x0 - minX);
        if (p->gouraud) {
            slope_start(&r, w0, w1, w2, area);
            slope_start(&g, w0, w1, w2, area);
            slope_start(&bl, w0, w1, w2, area);
        }
        if (p->textured) {
            slope_start(&u, w0, w1, w2, area);
            slope_start(&v, w0, w1, w2, area);
        }
        for (x = x0; x <= x1; ++x) {
            plot(p, x, y, p->gouraud ? r.value : a.r, p->gouraud ? g.value : a.g, p->gouraud ? bl.value : a.b,
                p->textured ? u.value : 0, p->textured ? v.value : 0, dither);
            if (p->gouraud) {
                slope_next(&r, area);
                slope_next(&g, area);
                slope_next(&bl, area);
            }
            if (p->textured) {
                slope_next(&u, area);
                slope_next(&v, area);
            }
        }
    }
}

static void draw_triangle(const PrimInfo* p, Vertex a, Vertex b, Vertex c)
{
    int minX, minY, maxX, maxY;
    int64_t area;
    int dither;

    /* Hardware rejects triangles spanning more than 1023 x 511 pixels. */
    minX = a.x < b.x ? (a.x < c.x ? a.x : c.x) : (b.x < c.x ? b.x : c.x);
    maxX = a.x > b.x ? (a.x > c.x ? a.x : c.x) : (b.x > c.x ? b.x : c.x);
    minY = a.y < b.y ? (a.y < c.y ? a.y : c.y) : (b.y < c.y ? b.y : c.y);
    maxY = a.y > b.y ? (a.y > c.y ? a.y : c.y) : (b.y > c.y ? b.y : c.y);
    if (maxX - minX > 1023 || maxY - minY > 511) {
        return;
    }
    area = edge(&a, &b, c.x, c.y);
    if (area == 0) {
        return;
    }
    if (area < 0) { /* make the winding counter-clockwise */
        Vertex t = b;
        b = c;
        c = t;
        area = -area;
    }
    if (minX < st.clipX0) minX = st.clipX0;
    if (minY < st.clipY0) minY = st.clipY0;
    if (maxX > st.clipX1) maxX = st.clipX1;
    if (maxY > st.clipY1) maxY = st.clipY1;
    if (minX <= maxX && minY <= maxY) {
        note_write(minX, minY, maxX, maxY, 0);
        if (pc_gpu_skip_pixels) {
            mark_skipped(minX, minY, maxX, maxY);
        }
    }
    if (pc_gpu_skip_pixels) {
        return;
    }

    dither = pc_gpu_dither_enabled && st.dither && (p->gouraud || (p->textured && !p->raw));
    if (minX <= maxX) {
        /* One loop for each kind: what its pixels don't use is left out. */
        int box[4] = { minX, minY, maxX, maxY };
        PrimInfo q = *p;
        if (p->textured && p->raw) {
            q.gouraud = 0; /* the texture's colours as they are */
            q.textured = q.raw = 1;
            triangle_rows(&q, a, b, c, (int)area, box, dither);
        } else if (p->textured && p->gouraud) {
            q.textured = q.gouraud = 1;
            q.raw = 0;
            triangle_rows(&q, a, b, c, (int)area, box, dither);
        } else if (p->textured) {
            q.textured = 1;
            q.gouraud = q.raw = 0;
            triangle_rows(&q, a, b, c, (int)area, box, dither);
        } else if (p->gouraud) {
            q.gouraud = 1;
            q.textured = 0;
            triangle_rows(&q, a, b, c, (int)area, box, dither);
        } else {
            q.gouraud = q.textured = 0;
            triangle_rows(&q, a, b, c, (int)area, box, dither);
        }
    }
}

/* ---- Lines and rectangles ---------------------------------------------- */

static void draw_line(const PrimInfo* p, Vertex a, Vertex b)
{
    int dx = b.x - a.x, dy = b.y - a.y;
    int steps = (dx < 0 ? -dx : dx) > (dy < 0 ? -dy : dy) ? (dx < 0 ? -dx : dx) : (dy < 0 ? -dy : dy);
    int i;
    int dither = pc_gpu_dither_enabled && st.dither && p->gouraud;

    if ((dx < 0 ? -dx : dx) > 1023 || (dy < 0 ? -dy : dy) > 511) {
        return;
    }
    {
        /* plot() clips every pixel to the drawing area: clip the box too. */
        int x0 = a.x < b.x ? a.x : b.x, y0 = a.y < b.y ? a.y : b.y;
        int x1 = a.x > b.x ? a.x : b.x, y1 = a.y > b.y ? a.y : b.y;
        if (x0 < st.clipX0) x0 = st.clipX0;
        if (y0 < st.clipY0) y0 = st.clipY0;
        if (x1 > st.clipX1) x1 = st.clipX1;
        if (y1 > st.clipY1) y1 = st.clipY1;
        if (x0 <= x1 && y0 <= y1) {
            note_write(x0, y0, x1, y1, 0);
            if (pc_gpu_skip_pixels) {
                mark_skipped(x0, y0, x1, y1);
            }
        }
    }
    if (pc_gpu_skip_pixels) {
        return;
    }
    for (i = 0; i <= steps; ++i) {
        int x = steps ? a.x + (dx * i + (dx >= 0 ? steps / 2 : -steps / 2)) / steps : a.x;
        int y = steps ? a.y + (dy * i + (dy >= 0 ? steps / 2 : -steps / 2)) / steps : a.y;
        int r = steps ? a.r + (b.r - a.r) * i / steps : a.r;
        int g = steps ? a.g + (b.g - a.g) * i / steps : a.g;
        int bl = steps ? a.b + (b.b - a.b) * i / steps : a.b;
        plot(p, x, y, r, g, bl, 0, 0, dither);
    }
}

static void draw_rect(const PrimInfo* p, Vertex a, int w, int h)
{
    int x, y;
    if (w > 0 && h > 0) {
        int x0 = a.x < st.clipX0 ? st.clipX0 : a.x, y0 = a.y < st.clipY0 ? st.clipY0 : a.y;
        int x1 = a.x + w - 1 > st.clipX1 ? st.clipX1 : a.x + w - 1;
        int y1 = a.y + h - 1 > st.clipY1 ? st.clipY1 : a.y + h - 1;
        if (x0 <= x1 && y0 <= y1) {
            note_write(x0, y0, x1, y1, 0);
            if (pc_gpu_skip_pixels) {
                mark_skipped(x0, y0, x1, y1);
            }
        }
    }
    if (pc_gpu_skip_pixels) {
        return;
    }
    for (y = 0; y < h; ++y) {
        for (x = 0; x < w; ++x) {
            plot(p, a.x + x, a.y + y, a.r, a.g, a.b, a.u + x, a.v + y, 0);
        }
    }
}

/* ---- Command decoding --------------------------------------------------- */

static void decode_color(uint32_t w, Vertex* v)
{
    v->r = (int)(w & 0xFF);
    v->g = (int)((w >> 8) & 0xFF);
    v->b = (int)((w >> 16) & 0xFF);
}

static void decode_xy(uint32_t w, Vertex* v)
{
    /* The vertex is 11-bit signed; the drawing offset is added without
     * wrapping (out-of-range results are clipped, as on hardware). */
    v->x = sext11(w) + st.offsetX;
    v->y = sext11(w >> 16) + st.offsetY;
}

static void decode_uv(uint32_t w, Vertex* v)
{
    v->u = (int)(w & 0xFF);
    v->v = (int)((w >> 8) & 0xFF);
}

/* Number of words of the GP0 command starting with `cmd` (polylines: minimum). */
static int command_words(uint32_t cmd)
{
    int op = (int)(cmd >> 24);
    if (op >= 0x20 && op < 0x40) {
        int verts = (op & 0x08) ? 4 : 3;
        int tex = (op & 0x04) ? 1 : 0;
        int shaded = (op & 0x10) ? 1 : 0;
        return 1 + verts * (1 + tex) + (shaded ? verts - 1 : 0);
    }
    if (op >= 0x40 && op < 0x60) {
        return (op & 0x10) ? 4 : 3;
    }
    if (op >= 0x60 && op < 0x80) {
        return 2 + ((op & 0x04) ? 1 : 0) + (((op >> 3) & 3) == 0 ? 1 : 0);
    }
    switch (op) {
    case 0x02: return 3;
    default:
        if (op >= 0x80 && op < 0xA0) return 4;
        if (op >= 0xA0 && op < 0xE0) return 3; /* plus data for 0xA0 */
        return 1;
    }
}

/* --in-between: a command without records: its corners' places halfway.
 * Parts around a 3D point move with it as one; the others stay. */
static void between(const PrimInfo* p, Vertex* v, int n, int size)
{
    int xy[4][2], i, part = hudAt == -1 ? 0 : hudAt == 0 || hudAt == 160 || hudAt == 320 ? -1 : hudPart + 1;
    uint32_t key = (*p->src >> 24) * 16777619u + (uint32_t)size + (uint32_t)n;
    PcBetween mid[4];
    for (i = 0; i < n; ++i) {
        uint32_t look = p->textured ? (uint32_t)(v[i].u | v[i].v << 8) : (uint32_t)(v[i].r | v[i].g << 8 | v[i].b << 16);
        key = (key ^ look) * 16777619u;
        xy[i][0] = v[i].x - st.offsetX;
        xy[i][1] = v[i].y - st.offsetY;
        v[i].mid.from = 0;
    }
    key = (key ^ (uint32_t)(p->textured ? p->clutX | p->clutY << 10 | st.texPageX << 19 | st.texPageY << 21 : 0)) * 16777619u;
    /* A see-through square facing the screen is a puff of smoke, a flame: its
     * picture goes from one to the next, and says nothing of which one it is. */
    if (part < 0 || (part == 0 && p->textured && p->semi && n == 4 && xy[0][0] == xy[2][0] && xy[0][1] == xy[1][1])
        || (part == 0 && p->textured && p->semi && n == 4 && xy[0][0] == xy[1][0] && xy[0][1] == xy[2][1])) {
        return;
    }
    pc_between_find(key ^ key >> 15, n, (const int (*)[2])xy, part, mid);
    for (i = 0; i < n; ++i) {
        v[i].mid = mid[i];
        v[i].mid.x += (float)st.offsetX;
        v[i].mid.y += (float)st.offsetY;
    }
}

static void exact_corner(Vertex* v, const PcSteady* exact)
{
    v->mid = exact->mid;
    v->mid.x += (float)st.offsetX;
    v->mid.y += (float)st.offsetY;
    v->fx = exact->x + (float)st.offsetX;
    v->fy = exact->y + (float)st.offsetY;
    v->q = exact->q;
}

/* The room's own surfaces hide each other by their depth: see pc_gpu_draw_list. */
enum { DEPTH_OFF, DEPTH_FIRST, DEPTH_KNOWN };
static PC_HOST int roomDepth;

static int exec_polygon(const uint32_t* w, int avail)
{
    uint32_t cmd = w[0], xy[4];
    int op = (int)(cmd >> 24);
    PrimInfo p;
    Vertex v[4];
    int verts = (op & 0x08) ? 4 : 3;
    int i, k = 1;
    int need = command_words(cmd);

    if (need > avail) {
        return avail;
    }
    p.gouraud = (op & 0x10) != 0;
    p.textured = (op & 0x04) != 0;
    p.semi = (op & 0x02) != 0;
    p.raw = (op & 0x01) != 0;
    p.clutX = p.clutY = 0;
    p.src = w;
    memset(v, 0, sizeof v);
    for (i = 0; i < verts; ++i) {
        if (i == 0) {
            decode_color(cmd, &v[0]);
        } else if (p.gouraud) {
            decode_color(w[k++], &v[i]);
        } else {
            v[i].r = v[0].r;
            v[i].g = v[0].g;
            v[i].b = v[0].b;
        }
        xy[i] = w[k];
        decode_xy(w[k++], &v[i]);
        if (p.textured) {
            uint32_t uv = w[k++];
            decode_uv(uv, &v[i]);
            if (i == 0) { /* CLUT in the first UV word */
                p.clutX = (int)((uv >> 16) & 0x3F) * 16;
                p.clutY = (int)((uv >> 22) & 0x1FF);
            } else if (i == 1) { /* texture page in the second */
                uint32_t tp = (uv >> 16) & 0x1FF;
                set_tpage((tp & 0x1FF) | ((uint32_t)st.dither << 9));
            }
        }
    }
    if (p.textured && p.raw) {
        for (i = 0; i < verts; ++i) {
            v[i].r = v[i].g = v[i].b = 128;
        }
    }
    if (roomDepth == DEPTH_FIRST) {
        PcGlPrim g;
        PcSteady exact[4];
        gl_prim(&p, &g);
        if (p.semi || g.checkMask || pc_steady_find(w, verts, xy, exact) != 2) {
            return need;
        }
        g.steady = 1;
        g.depth = roomDepth;
        for (i = 0; i < verts; ++i) {
            exact_corner(&v[i], &exact[i]);
        }
        pc_gpu_gl_triangle(&g, &v[0], &v[1], &v[2]);
        if (verts == 4) {
            pc_gpu_gl_triangle(&g, &v[1], &v[2], &v[3]);
        }
        return need;
    }
    draw_triangle(&p, v[0], v[1], v[2]);
    if (verts == 4) {
        draw_triangle(&p, v[1], v[2], v[3]);
    }
    wire_triangle(&v[0], &v[1], &v[2], p.textured ? 1 : 0);
    if (verts == 4) {
        wire_triangle(&v[1], &v[2], &v[3], p.textured ? 1 : 0);
    }
    if (pc_gpu_gl_on) {
        PcGlPrim g;
        PcSteady exact[4];
        gl_prim(&p, &g);
        int found = pc_steady_on && !g.hud ? pc_steady_find(w, verts, xy, exact) : 0;
        if (found) {
            g.steady = pc_steady_shown;
            g.depth = found == 2 && !g.checkMask ? roomDepth : DEPTH_OFF;
            for (i = 0; i < verts; ++i) {
                exact_corner(&v[i], &exact[i]);
                if (!g.steady) { /* whole pixels, as the corners are */
                    v[i].mid.x = (float)v[i].x + floorf(exact[i].mid.x - exact[i].x + 0.5f);
                    v[i].mid.y = (float)v[i].y + floorf(exact[i].mid.y - exact[i].y + 0.5f);
                }
            }
        } else if (pc_between_on) {
            between(&p, v, verts, 0);
        }
        if (verts == 4 && !p.textured && v[0].x == v[2].x && v[1].x == v[3].x) {
            hud_span(&g);
        }
        if (verts == 4 && p.textured && !p.gouraud && !g.steady) {
            picture_tile(&g, v);
        }
        g.upright = verts == 4 && !g.steady && is_upright(&g, v);
        pc_gpu_gl_triangle(&g, &v[0], &v[1], &v[2]);
        if (verts == 4) {
            pc_gpu_gl_triangle(&g, &v[1], &v[2], &v[3]);
        }
    }
    return need;
}

static int exec_line(const uint32_t* w, int avail)
{
    uint32_t cmd = w[0];
    int op = (int)(cmd >> 24);
    PrimInfo p;
    Vertex a, b;
    int k = 1;

    memset(&p, 0, sizeof p);
    p.src = w;
    p.gouraud = (op & 0x10) != 0;
    p.semi = (op & 0x02) != 0;
    memset(&a, 0, sizeof a);
    decode_color(cmd, &a);
    if (k >= avail) {
        return avail;
    }
    decode_xy(w[k++], &a);
    for (;;) {
        b = a;
        if (p.gouraud) {
            if (k >= avail) break;
            if ((op & 0x08) && (w[k] & 0xF000F000) == 0x50005000) { ++k; break; }
            decode_color(w[k++], &b);
        }
        if (k >= avail) break;
        if ((op & 0x08) && (w[k] & 0xF000F000) == 0x50005000) { ++k; break; }
        decode_xy(w[k++], &b);
        draw_line(&p, a, b);
        if (pc_gpu_gl_on) {
            PcGlPrim g;
            gl_prim(&p, &g);
            if (a.y == b.y) { /* a bar drawn line by line */
                hud_span(&g);
            }
            if (pc_between_on) {
                Vertex ends[2] = { a, b };
                between(&p, ends, 2, 0);
                a.mid = ends[0].mid;
                b.mid = ends[1].mid;
            }
            pc_gpu_gl_line(&g, &a, &b);
        }
        a = b;
        if (!(op & 0x08)) {
            break; /* single segment */
        }
    }
    return k;
}

static int exec_rect(const uint32_t* w, int avail)
{
    uint32_t cmd = w[0];
    int op = (int)(cmd >> 24);
    PrimInfo p;
    Vertex a;
    int width, height, k = 1;
    int need = command_words(cmd);

    if (need > avail) {
        return avail;
    }
    memset(&p, 0, sizeof p);
    p.src = w;
    memset(&a, 0, sizeof a);
    p.textured = (op & 0x04) != 0;
    p.semi = (op & 0x02) != 0;
    p.raw = (op & 0x01) != 0;
    decode_color(cmd, &a);
    decode_xy(w[k++], &a);
    if (p.textured) {
        uint32_t uv = w[k++];
        decode_uv(uv, &a);
        p.clutX = (int)((uv >> 16) & 0x3F) * 16;
        p.clutY = (int)((uv >> 22) & 0x1FF);
        if (p.raw) {
            a.r = a.g = a.b = 128;
        }
    }
    switch ((op >> 3) & 3) {
    case 0:
        width = (int)(w[k] & 0x3FF);
        height = (int)((w[k] >> 16) & 0x1FF);
        ++k;
        break;
    case 1: width = height = 1; break;
    case 2: width = height = 8; break;
    default: width = height = 16; break;
    }
    draw_rect(&p, a, width, height);
    if (pc_gpu_wire_on) {
        wire_edge(a.x, a.y, a.x + width, a.y, 2);
        wire_edge(a.x + width, a.y, a.x + width, a.y + height, 2);
        wire_edge(a.x + width, a.y + height, a.x, a.y + height, 2);
        wire_edge(a.x, a.y + height, a.x, a.y, 2);
    }
    if (pc_gpu_gl_on) {
        PcGlPrim g;
        gl_prim(&p, &g);
        if ((uintptr_t)w >= blurFrom && (uintptr_t)w < blurTo && pc_gpu_gl_blurs()) {
            if (!blurDrawn) {
                blurDrawn = 1;
                g.texPageX = 704;
                pc_gpu_gl_blur(&g, st.offsetX, st.offsetY);
            }
            return k;
        }
        if (!p.textured || st.texDepth == 2) { /* 2: the picture behind, copied (fading rows) */
            hud_span(&g);
        }
        if (pc_between_on) {
            between(&p, &a, 1, width << 16 | height);
        }
        pc_gpu_gl_rect(&g, &a, width, height);
    }
    return k;
}

void pc_gpu_fill(int x, int y, int w, int h, uint32_t rgb24)
{
    if (w > 0 && h > 0) {
        note_write(x, y, x + w - 1, y + h - 1, 0);
        clear_skipped(x, y, w, h);
    }
    uint16_t c = rgb24_to_15(rgb24);
    int i, j;
    pick_mark(x, y, w, h, PC_GPU_PICK_FILL);
    /* Fill ignores the drawing area and mask; coordinates wrap in VRAM. */
    for (j = 0; j < h; ++j) {
        for (i = 0; i < w; ++i) {
            pc_vram[(y + j) & (PC_VRAM_H - 1)][(x + i) & (PC_VRAM_W - 1)] = c;
        }
    }
    if (pc_gpu_gl_on) {
        pc_gpu_gl_fill(x, y, w, h, rgb24);
    }
}

static void load_pixels(int x, int y, int w, int h, const uint16_t* src);

void pc_gpu_load(int x, int y, int w, int h, const uint16_t* src)
{
    load_pixels(x, y, w, h, src);
    if (pc_gpu_gl_on && src != NULL && w > 0 && h > 0) {
        pc_gpu_gl_load(x, y, w, h);
    }
}

static void load_pixels(int x, int y, int w, int h, const uint16_t* src)
{
    if (w > 0 && h > 0) {
        note_write(x, y, x + w - 1, y + h - 1, 1);
        clear_skipped(x, y, w, h);
    }
    int i, j;
    if (src == NULL || w <= 0 || h <= 0) {
        return;
    }
    pick_mark(x, y, w, h, PC_GPU_PICK_LOAD);
    for (j = 0; j < h; ++j) {
        for (i = 0; i < w; ++i) {
            uint16_t* dst = &pc_vram[(y + j) & (PC_VRAM_H - 1)][(x + i) & (PC_VRAM_W - 1)];
            uint16_t pix = *src++;
            if (st.checkMask && (*dst & 0x8000)) {
                continue;
            }
            *dst = st.setMask ? (uint16_t)(pix | 0x8000) : pix;
        }
    }
}

void pc_gpu_store(int x, int y, int w, int h, uint16_t* dst)
{
    int i, j;
    if (dst == NULL || w <= 0 || h <= 0) {
        return;
    }
    check_skipped_read(x, y, w, h, "StoreImage/MoveImage");
    for (j = 0; j < h; ++j) {
        for (i = 0; i < w; ++i) {
            *dst++ = pc_vram[(y + j) & (PC_VRAM_H - 1)][(x + i) & (PC_VRAM_W - 1)];
        }
    }
}

void pc_gpu_move(int sx, int sy, int dx, int dy, int w, int h)
{
    /* Heap, not static: see the address window check in platform.c. */
    static PC_HOST uint16_t* tmp;
    if (w <= 0 || h <= 0 || w > PC_VRAM_W || h > PC_VRAM_H) {
        return;
    }
    if (tmp == NULL && (tmp = malloc(sizeof(uint16_t) * PC_VRAM_W * PC_VRAM_H)) == NULL) {
        pc_fatal("gpu: out of memory");
    }
    /* Through a temporary so overlapping copies behave like a snapshot. */
    pc_gpu_store(sx, sy, w, h, tmp);
    load_pixels(dx, dy, w, h, tmp);
    if (pc_gpu_gl_on) {
        if (st.checkMask) {
            pc_gpu_gl_load(dx, dy, w, h); /* the native result, mask test done */
        } else {
            pc_gpu_gl_move(sx, sy, dx, dy, w, h);
        }
    }
}

/* Width/height fields of transfer commands: 0 means the maximum. */
static int size_field(uint32_t v, int max) { return v == 0 ? max : (int)v; }

void pc_gpu_exec(const uint32_t* w, int count)
{
    int i = 0;
    while (i < count) {
        uint32_t cmd = w[i];
        int op = (int)(cmd >> 24);
        int avail = count - i;
        int used = 1;
        hudAt = hudCount > 0 ? hud_part((uintptr_t)&w[i]) : -1;

        if (op >= 0x20 && op < 0x40) {
            used = exec_polygon(w + i, avail);
        } else if (roomDepth == DEPTH_FIRST && op < 0xE0) {
            used = count; /* polygons and the drawing state only */
        } else if (op >= 0x40 && op < 0x60) {
            used = exec_line(w + i, avail);
        } else if (op >= 0x60 && op < 0x80) {
            used = exec_rect(w + i, avail);
        } else if (op == 0x02 && avail >= 3) {
            int x = (int)(w[i + 1] & 0x3F0), y = (int)((w[i + 1] >> 16) & 0x1FF);
            int fw = (int)(((w[i + 2] & 0x3FF) + 15) & ~15u), fh = (int)((w[i + 2] >> 16) & 0x1FF);
            pc_gpu_fill(x, y, fw, fh, cmd & 0xFFFFFF);
            used = 3;
        } else if (op >= 0x80 && op < 0xA0 && avail >= 4) {
            pc_gpu_move((int)(w[i + 1] & 0x3FF), (int)((w[i + 1] >> 16) & 0x1FF),
                (int)(w[i + 2] & 0x3FF), (int)((w[i + 2] >> 16) & 0x1FF),
                size_field(w[i + 3] & 0x3FF, PC_VRAM_W), size_field((w[i + 3] >> 16) & 0x1FF, PC_VRAM_H));
            used = 4;
        } else if (op >= 0xA0 && op < 0xC0 && avail >= 3) {
            /* CPU-to-VRAM transfer embedded in the packet. */
            int x = (int)(w[i + 1] & 0x3FF), y = (int)((w[i + 1] >> 16) & 0x1FF);
            int tw = size_field(w[i + 2] & 0x3FF, PC_VRAM_W);
            int th = size_field((w[i + 2] >> 16) & 0x1FF, PC_VRAM_H);
            int dataWords = (tw * th + 1) / 2;
            if (dataWords > avail - 3) {
                dataWords = avail - 3;
                th = dataWords * 2 / tw;
            }
            pc_gpu_load(x, y, tw, th, (const uint16_t*)(w + i + 3));
            used = 3 + dataWords;
        } else {
            switch (op) {
            case 0xE1: set_tpage(cmd); break;
            case 0xE2:
                st.texWinMaskX = (int)(cmd & 0x1F);
                st.texWinMaskY = (int)((cmd >> 5) & 0x1F);
                st.texWinOffX = (int)((cmd >> 10) & 0x1F);
                st.texWinOffY = (int)((cmd >> 15) & 0x1F);
                break;
            case 0xE3:
                st.clipX0 = (int)(cmd & 0x3FF);
                st.clipY0 = (int)((cmd >> 10) & 0x1FF);
                break;
            case 0xE4:
                st.clipX1 = (int)(cmd & 0x3FF);
                st.clipY1 = (int)((cmd >> 10) & 0x1FF);
                break;
            case 0xE5:
                st.offsetX = sext11(cmd);
                st.offsetY = sext11(cmd >> 11);
                break;
            case 0xE6:
                st.setMask = (int)(cmd & 1);
                st.checkMask = (int)((cmd >> 1) & 1);
                break;
            default:
                break; /* 0x00 nop, 0x01 cache flush, 0x1F irq: nothing to do */
            }
        }
        if (used <= 0) {
            used = 1; /* always make progress */
        }
        i += used;
    }
}

/* Valid packet addresses: emulated PS1 RAM and the executable's data. */
extern char __executable_start[];
extern char _end[];

static int packet_ok(uint32_t addr, int words)
{
    uint32_t end = addr + (uint32_t)words * 4 + 4;
    int inRam = addr >= PC_PSX_RAM_BASE && end <= PC_PSX_RAM_BASE + PC_PSX_RAM_SIZE;
    int inExe = addr >= (uint32_t)__executable_start && end <= (uint32_t)_end;
    return (addr & 3) == 0 && (inRam || inExe);
}

static void draw_list(const uint32_t* packet)
{
    /* Each packet: header word = (length in words << 24) | next address (24
     * bits, 0xFFFFFF terminates), then `length` command words. The PS1 RAM
     * window is 0x80000000-0x80FFFFFF, so the full pointer is 0x80xxxxxx. */
    uint32_t addr = (uint32_t)packet;
    int guard = 1 << 20; /* protects against a corrupted, cyclic list */

    while (guard-- > 0) {
        const uint32_t* p = (const uint32_t*)addr;
        uint32_t header, next;
        int len;
        if (!packet_ok(addr, 0)) {
            pc_log("gpu: bad packet address 0x%08X, list abandoned", addr);
            return;
        }
        header = p[0];
        len = (int)(header >> 24);
        next = header & 0xFFFFFF;
        if (len > 0) {
            if (!packet_ok(addr, len)) {
                pc_log("gpu: packet at 0x%08X overruns memory, list abandoned", addr);
                return;
            }
            pc_gpu_exec(p + 1, len);
        }
        if (next == 0xFFFFFF) {
            return;
        }
        addr = 0x80000000u | next;
    }
    pc_log("gpu: ordering table too long or cyclic, stopped");
}

/* QA, VS_DEPTH_CHECK=EVERY:PREFIX: each EVERY-th picture also without the
 * depth; where the two differ, both are kept (PREFIX-FRAME-off.ppm, -on.ppm).
 * See port/tools/window_check.py. */
static uint8_t* depth_check(const char* prefix, const uint8_t* other)
{
    int s = 1, x = st.clipX0, y = st.clipY0, w = st.clipX1 - x + 1, h = st.clipY1 - y + 1, i, n = 0;
    unsigned fbo;
    uint8_t* rgba;
    pc_gpu_gl_finish(&fbo, &s);
    rgba = w > 0 && h > 0 ? calloc((size_t)PC_VRAM_W * PC_VRAM_H * 4, (size_t)s * s) : NULL;
    if (rgba == NULL || !pc_gpu_backend->read(x * s, y * s, w * s, h * s, rgba) || other == NULL) {
        return rgba;
    }
    for (i = 0; i < w * s * h * s; ++i) {
        n += abs(rgba[i * 4] - other[i * 4]) + abs(rgba[i * 4 + 1] - other[i * 4 + 1]) > 32;
    }
    pc_log("depth check: picture %ld, %d of %d pixels", pc_frames_shown(), n, w * s * h * s);
    for (i = 0; n > 0 && i < 2; ++i) {
        char path[512];
        FILE* f;
        snprintf(path, sizeof path, "%s-%ld-%s.ppm", prefix, pc_frames_shown(), i ? "on" : "off");
        f = fopen(path, "wb");
        if (f != NULL) {
            fprintf(f, "P6\n%d %d\n255\n", w * s, h * s);
            for (int k = 0; k < w * s * h * s; ++k) {
                fwrite((i ? rgba : other) + k * 4, 3, 1, f);
            }
            fclose(f);
        }
    }
    return rgba;
}

/* The PS1 has no depth buffer: the game draws from far to near, each polygon
 * at the place of its farthest corner. A large wall can so come before a wheel
 * that is partly inside it, or the game draws the wheel's object some places
 * later than its distance: its spokes then show through the wall. With
 * --steady-textures the depth of the room's corners is known exactly: the list
 * is gone through once for the depth of its nearest surfaces, then drawn in
 * the game's order, without what of the room lies clearly behind them. People,
 * effects, shadows and the display keep the game's order among all. */
void pc_gpu_draw_list(const uint32_t* packet)
{
    static PC_HOST int off = -1;
    static PC_HOST const char* check;
    uint8_t* without = NULL;
    int due;
    if (off < 0) {
        off = getenv("VS_NO_DEPTH") != NULL; /* QA */
        check = getenv("VS_DEPTH_CHECK");
    }
    due = check != NULL && pc_steady_shown && pc_gpu_gl_on && atoi(check) > 0 && pc_frames_shown() % atoi(check) == 0;
    if (due) {
        __typeof__(st) was = st;
        draw_list(packet);
        without = depth_check(NULL, NULL);
        st = was;
    }
    if (pc_steady_shown && pc_gpu_gl_on && !off) {
        __typeof__(st) was = st;
        pc_gpu_gl_depth_begin();
        roomDepth = DEPTH_FIRST;
        draw_list(packet);
        st = was;
        roomDepth = pc_gpu_gl_depth_known() ? DEPTH_KNOWN : DEPTH_OFF;
    }
    draw_list(packet);
    roomDepth = DEPTH_OFF;
    if (due) {
        free(depth_check(strchr(check, ':') ? strchr(check, ':') + 1 : "depth", without));
        free(without);
    }
}

int pc_gpu_snapshot(uint8_t* rgb, int capacity, int* outW, int* outH)
{
    int w = pc_display.w, h = pc_display.h, x, y;
    if (w <= 0 || h <= 0 || w > PC_VRAM_W || h > PC_VRAM_H || capacity < w * h * 3) {
        return 0;
    }
    for (y = 0; y < h; ++y) {
        int vy = (pc_display.y + y) & (PC_VRAM_H - 1);
        for (x = 0; x < w; ++x) {
            uint8_t* o = rgb + (y * w + x) * 3;
            if (!pc_display.enabled) {
                o[0] = o[1] = o[2] = 0;
            } else if (pc_display.rgb24) {
                /* 24-bit: 3 bytes per pixel packed in the 16-bit VRAM row. */
                const uint8_t* row = (const uint8_t*)pc_vram[vy];
                int byte = pc_display.x * 2 + x * 3;
                o[0] = row[(byte + 0) % (PC_VRAM_W * 2)];
                o[1] = row[(byte + 1) % (PC_VRAM_W * 2)];
                o[2] = row[(byte + 2) % (PC_VRAM_W * 2)];
            } else {
                uint16_t c = pc_vram[vy][(pc_display.x + x) & (PC_VRAM_W - 1)];
                o[0] = (uint8_t)(((c & 0x1F) << 3) | ((c & 0x1F) >> 2));
                o[1] = (uint8_t)((((c >> 5) & 0x1F) << 3) | (((c >> 5) & 0x1F) >> 2));
                o[2] = (uint8_t)((((c >> 10) & 0x1F) << 3) | (((c >> 10) & 0x1F) >> 2));
            }
        }
    }
    *outW = w;
    *outH = h;
    return 1;
}
