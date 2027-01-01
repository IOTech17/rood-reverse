/* Hardware renderer: see pc_gpu_gl.h. The first part decides what is drawn
 * and hands it to a backend (pc_gpu_backend.h): OpenGL, the gl_* functions of
 * this file, or Vulkan (gpu_vk.c, whose shaders are made from the ones here by
 * port/tools/vkshaders.py: run it after changing one). Every rule follows the software GPU
 * (gpu.c), so at scale 1 with exact colours both pictures can be compared
 * pixel by pixel:
 *  - geometry is shifted by half a pixel: GL fills the pixels whose centre
 *    is inside, the PS1 the pixels whose integer corner is inside;
 *  - 15-bit textures read from VRAM the game drew into (its screen
 *    effects: the frame buffers reused as textures) take their colours
 *    from a copy of the scaled target, so they keep the resolution;
 *  - texture coordinates and colours are interpolated, then floored, as
 *    gpu.c's integer interpolation truncates;
 *  - textures (4-bit, 8-bit with their CLUT, 15-bit) are decoded in the
 *    fragment shader from a copy of the native VRAM (R16UI); texel 0 is
 *    transparent, modulation is texel * colour / 128 (--texture-filter,
 *    --anisotropy: the texels under the pixel averaged, transparent ones
 *    left out, a pixel less than half covered dropped);
 *  - semi-transparency maps to GL blending (mode 0 B/2 + F/2, 1 B + F,
 *    2 B - F, 3 B + F/4), on a target of 5 bits per colour with exact
 *    colours, where each result is cut to 5 bits as in gpu.c; a textured primitive blends only its texels with
 *    bit 15 set: it draws its opaque and its translucent texels in two
 *    passes;
 *  - the mask bit is the target's alpha (set by E6 or the texel's bit 15);
 *    the mask test (E6 bit 1) is a stencil pass from it (mask_prepass).
 *    Within one batch only E6's own bit protects later pixels (a texel's
 *    bit 15 counts from the next batch).
 * With --antialias the target has several samples per pixel: what reads it
 * (copies, the presentation) gets their average.
 * Lines are drawn as the software GPU's pixels (1x1 quads), so they match. */
#include "pc_gpu_gl.h"
#include "pc_gl.h"
#include "pc_gpu_backend.h"
#include "pc_gpu.h"
#include "pc_gte.h"
#include "pc_hud.h"
#include "pc_letters.h"
#include "pc_platform.h"
#include "pc_times.h"
#include "pc_texpack.h"

#include <stddef.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

PC_HOST int pc_gpu_gl_on;
PC_HOST int pc_gpu_gl_filter;
PC_HOST int pc_gpu_gl_aniso = 1;
PC_HOST int pc_gpu_gl_samples;

PC_HOST const PcGpuBackend* pc_gpu_backend = &pc_gpu_backend_gl;

static PC_HOST GLuint hiresTex, hiresFbo, movieProgram, movieTex, movieFbo, drawProgram, copyProgram, maskProgram, stencilRb, colourRb, vao, vbo, vramTex, target, targetFbo, flatFbo, tmpTex, tmpFbo, emptyVao;
static PC_HOST int scale = 1, exactColours;
static PC_HOST PcGpuVert* batch;
static PC_HOST int targetSamples;
/* --in-between: the batch's corners halfway, and whose each is (pc_between.h);
 * everything drawn for a picture, to draw it again. */
static PC_HOST PcGpuVert* batchMid;
static PC_HOST uint32_t* batchFrom;
typedef struct {
    enum { OP_DRAW, OP_FILL, OP_KEEP, OP_MOVE, OP_LOAD } op;
    PcGpuBatch b;
    int first, count;
    int at[6], area[4]; /* area: x0, y0, x1, y1 of what it drew */
    float colour[3];
    int elsewhere;
} Op;
static PC_HOST struct {
    Op* ops;
    PcGpuVert *now, *mid;
    uint32_t* from;
    int count, verts, whole; /* whole: all of it is here */
    uint32_t read;           /* the tiles its textures are in */
    uint16_t* had;           /* the texture copy's pixels, the whole VRAM */
    uint16_t* pixels;        /* of the loads: what was there, then what came */
    int pixelCount, loads;
    uint32_t pictures;       /* those of the pictures: effects read what is drawn, as it is at the end */
    int stash[4];
    int late; /* more was drawn there since it was drawn halfway */
} again;
#define OPS 4096
#define AGAIN_VERTS (1 << 18)
#define AGAIN_PIXELS (1 << 20)
static void again_log(const Op* op);
static void again_load(int x, int y, int w, int h, int tile);
static PC_HOST float shiftX, shiftY; /* of the next corner put */
static PC_HOST uint32_t shiftFrom;
static PC_HOST int batchCount;
static PC_HOST PcGpuBatch cur; /* the batch's state */
static PC_HOST uint32_t dirtyTiles; /* 16 x 2 tiles of 64 x 256 VRAM pixels */
/* Render-to-texture: per 16x16 VRAM block, 1 when its last writer was a
 * draw (not an upload or a fill). */
static PC_HOST uint8_t drawnBlocks[PC_VRAM_H / 16][PC_VRAM_W / 16];
static void flush(void);
static PC_HOST int rttLog = -1;

/* Texture packs (pc_texpack.h) and the editor's texture names: the uploads
 * still intact in VRAM (their content hash names their textures), found
 * through the 16x16 blocks they touch (up to 4 per block). Any other write
 * over one forgets it. */
typedef struct {
    int x, y, w, h, used;
    uint64_t hash;
} Upload;
#define UPLOADS 2048
#define PER_BLOCK 4
static PC_HOST Upload* uploads; /* heap */
static PC_HOST int16_t uploadAt[PC_VRAM_H / 16][PC_VRAM_W / 16][PER_BLOCK]; /* index + 1 */
static PC_HOST int uploadNext;
/* The primitive being queued, when replaced (textured 3; 4 tinted from
 * the palette primPal). */
static PC_HOST unsigned primTex, primPal;
static PC_HOST uint16_t primRep[4];
/* The texels it may show (first u, v, last u, v): what filtering stays in. */
static PC_HOST uint16_t primBox[4];

static void set_box(int u0, int v0, int u1, int v1)
{
    primBox[0] = (uint16_t)u0;
    primBox[1] = (uint16_t)v0;
    primBox[2] = (uint16_t)u1;
    primBox[3] = (uint16_t)v1;
}

/* Which texels the triangles show, per texture (page and palette): bit v / 8
 * of u[n] for column n, bit u / 8 of v[n] for row n. A triangle never shows
 * the texel at its far corner, so without filtering it does not matter that
 * this one is often the neighbour texture's first. Filtering takes it only
 * when another triangle shows it: a wall cut in several polygons, which
 * would have a seam otherwise. */
#define SHOWN 2048
static PC_HOST struct Shown {
    uint64_t key;
    uint32_t u[256], v[256];
}* shown; /* heap; the texture's hash is its place */

static void triangle_box(const PcGlPrim* p, int u0, int v0, int u1, int v1)
{
    uint64_t key = 1 + ((uint64_t)p->texPageX | (uint64_t)p->texPageY << 12 | (uint64_t)p->clutX << 24
        | (uint64_t)p->clutY << 36 | (uint64_t)p->texDepth << 48);
    struct Shown* s;
    uint32_t us, vs;
    set_box(u0, v0, u1, v1);
    if (pc_gpu_gl_filter == 0 || (shown == NULL && (shown = calloc(SHOWN, sizeof *shown)) == NULL)) {
        return;
    }
    s = &shown[(key * 0x9E3779B97F4A7C15ull) >> 53];
    if (s->key != key) {
        memset(s, 0, sizeof *s);
        s->key = key;
    }
    /* The 8-texel steps it covers across. */
    us = (uint32_t)((2ull << ((u1 > u0 ? u1 - 1 : u1) / 8)) - (1ull << (u0 / 8)));
    vs = (uint32_t)((2ull << ((v1 > v0 ? v1 - 1 : v1) / 8)) - (1ull << (v0 / 8)));
    for (int u = u0; u < u1 || u == u0; ++u) {
        s->u[u & 255] |= vs;
    }
    for (int v = v0; v < v1 || v == v0; ++v) {
        s->v[v & 255] |= us;
    }
    if (u1 > u0 && !(s->u[u1 & 255] & vs)) {
        primBox[2] = (uint16_t)(u1 - 1);
    }
    if (v1 > v0 && !(s->v[v1 & 255] & us)) {
        primBox[3] = (uint16_t)(v1 - 1);
    }
}

static void forget_upload(int i)
{
    Upload* u = &uploads[i];
    for (int by = u->y / 16; by <= (u->y + u->h - 1) / 16; ++by) {
        for (int bx = u->x / 16; bx <= (u->x + u->w - 1) / 16; ++bx) {
            for (int k = 0; k < PER_BLOCK; ++k) {
                if (uploadAt[by][bx][k] == i + 1) {
                    uploadAt[by][bx][k] = 0;
                }
            }
        }
    }
    u->used = 0;
}

/* Forgets the uploads overlapping [x0..x1] x [y0..y1] (clamped). */
static void forget_uploads(int x0, int y0, int x1, int y1)
{
    for (int by = y0 / 16; by <= y1 / 16; ++by) {
        for (int bx = x0 / 16; bx <= x1 / 16; ++bx) {
            for (int k = 0; k < PER_BLOCK; ++k) {
                int i = uploadAt[by][bx][k] - 1;
                if (i >= 0 && uploads[i].x <= x1 && x0 < uploads[i].x + uploads[i].w && uploads[i].y <= y1
                    && y0 < uploads[i].y + uploads[i].h) {
                    forget_upload(i);
                }
            }
        }
    }
}

static void remember_upload(int x, int y, int w, int h)
{
    int i = uploadNext;
    Upload* u;
    if (shown != NULL && w * h >= 64 * 128) { /* a room's textures */
        memset(shown, 0, SHOWN * sizeof *shown);
    }
    while (uploads[i].used && (i + 1) % UPLOADS != uploadNext) {
        i = (i + 1) % UPLOADS;
    }
    if (uploads[i].used) {
        forget_upload(i); /* all in use: the oldest slot goes */
    }
    uploadNext = (i + 1) % UPLOADS;
    u = &uploads[i];
    u->x = x;
    u->y = y;
    u->w = w;
    u->h = h;
    u->hash = pc_texpack_hash(x, y, w, h);
    u->used = 1;
    for (int by = y / 16; by <= (y + h - 1) / 16; ++by) {
        for (int bx = x / 16; bx <= (x + w - 1) / 16; ++bx) {
            int k = 0;
            while (k < PER_BLOCK && uploadAt[by][bx][k] != 0) {
                ++k;
            }
            if (k == PER_BLOCK) {
                forget_upload(uploadAt[by][bx][0] - 1); /* a crowded block: its first one goes */
                k = 0;
                while (uploadAt[by][bx][k] != 0) {
                    ++k;
                }
            }
            uploadAt[by][bx][k] = (int16_t)(i + 1);
        }
    }
}

/* The intact upload holding VRAM words r (inclusive), or NULL. */
static const Upload* upload_holding(const int* r)
{
    if (r[0] < 0 || r[1] < 0 || r[2] >= PC_VRAM_W || r[3] >= PC_VRAM_H) {
        return NULL;
    }
    for (int k = 0; k < PER_BLOCK; ++k) {
        int i = uploadAt[r[1] / 16][r[0] / 16][k] - 1;
        if (i >= 0 && r[0] >= uploads[i].x && r[1] >= uploads[i].y && r[2] < uploads[i].x + uploads[i].w
            && r[3] < uploads[i].y + uploads[i].h) {
            return &uploads[i];
        }
    }
    return NULL;
}

int pc_gpu_gl_texture_name(int pageX, int pageY, int depth, int clutX, int clutY, int u0, int v0, int u1, int v1,
    char* out, int size)
{
    int t = depth == 0 ? 4 : depth == 1 ? 2 : 1;
    int r[4] = { pageX + u0 / t, pageY + v0, pageX + u1 / t, pageY + v1 };
    const Upload* u = upload_holding(r);
    if (u == NULL) {
        return 0;
    }
    pc_texpack_name(out, size, u->hash, depth, clutX, clutY);
    return 1;
}

/* A textured primitive reading VRAM words r (inclusive) inside one intact
 * upload whose texture the pack replaces: marked textured 3 (4 when the
 * image was painted for another palette). */
static void replace_texture(PcGlPrim* q, const int* r)
{
    const Upload* u = upload_holding(r);
    int t = q->texDepth == 0 ? 4 : q->texDepth == 1 ? 2 : 1;
    unsigned tex, pal = 0;
    if (u == NULL) {
        return;
    }
    tex = pc_texpack_find(u->x, u->y, u->w, u->h, u->hash, q->texDepth, q->clutX, q->clutY, &pal);
    if (tex != 0) {
        q->textured = pal != 0 ? 4 : 3;
        primTex = tex;
        primPal = pal;
        primRep[0] = (uint16_t)(u->x * t);
        primRep[1] = (uint16_t)u->y;
        primRep[2] = (uint16_t)(u->w * t);
        primRep[3] = (uint16_t)u->h;
    }
}
PC_HOST long pc_gpu_gl_rtt_frame = -1;

static void mark_blocks(int x0, int y0, int x1, int y1, uint8_t v)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= PC_VRAM_W) x1 = PC_VRAM_W - 1;
    if (y1 >= PC_VRAM_H) y1 = PC_VRAM_H - 1;
    if (x0 <= x1 && y0 <= y1) {
        forget_uploads(x0, y0, x1, y1);
    }
    for (int by = y0 / 16; by <= y1 / 16 && y0 <= y1; ++by) {
        for (int bx = x0 / 16; bx <= x1 / 16 && x0 <= x1; ++bx) {
            drawnBlocks[by][bx] = v;
        }
    }
}

/* VS_GL_RTT_LOG=1 (QA): textured primitives whose texels come from drawn
 * blocks, once per page/depth/area. */
static int rtt_check(const PcGlPrim* p, int u0, int v0, int u1, int v1, int* rect)
{
    static PC_HOST uint32_t seen[64];
    static PC_HOST int seenCount;
    int wordsPerTexel4 = p->texDepth == 0 ? 4 : p->texDepth == 1 ? 2 : 1;
    int x0 = p->texPageX + u0 / wordsPerTexel4, x1 = p->texPageX + u1 / wordsPerTexel4;
    int y0 = p->texPageY + v0, y1 = p->texPageY + v1, hit = 0;
    uint32_t key;
    if (rttLog < 0) {
        const char* e = getenv("VS_GL_RTT_LOG");
        rttLog = e != NULL && *e == '1';
    }
    rect[0] = x0;
    rect[1] = y0;
    rect[2] = x1;
    rect[3] = y1;
    for (int by = y0 / 16; by <= y1 / 16 && by < PC_VRAM_H / 16; ++by) {
        for (int bx = x0 / 16; bx <= x1 / 16 && bx < PC_VRAM_W / 16; ++bx) {
            hit |= drawnBlocks[by][bx];
        }
    }
    if (hit) {
        pc_gpu_gl_rtt_frame = pc_frames_shown();
    }
    if (!hit || !rttLog) {
        return hit;
    }
    key = (uint32_t)(x0 / 16) | ((uint32_t)(y0 / 16) << 6) | ((uint32_t)p->texDepth << 12) | ((uint32_t)p->semi << 14);
    for (int i = 0; i < seenCount; ++i) {
        if (seen[i] == key) {
            return hit;
        }
    }
    if (seenCount < 64) {
        seen[seenCount++] = key;
    }
    pc_log("gl rtt: frame %ld reads drawn VRAM %d,%d-%d,%d (page %d,%d depth %d%s)", pc_frames_shown(), x0, y0, x1,
        y1, p->texPageX, p->texPageY, p->texDepth, p->semi ? ", semi" : "");
    return hit;
}

/* A 15-bit textured primitive reading drawn VRAM: its source area (VRAM
 * rect, inclusive) copied from the target (what is queued is drawn first),
 * and the primitive marked to read it (textured 2). */
static void hires_source(PcGlPrim* q, const int* r)
{
    int x0 = r[0] < 0 ? 0 : r[0], y0 = r[1] < 0 ? 0 : r[1];
    int x1 = r[2] >= PC_VRAM_W ? PC_VRAM_W - 1 : r[2], y1 = r[3] >= PC_VRAM_H ? PC_VRAM_H - 1 : r[3];
    if (x1 < x0 || y1 < y0) {
        return;
    }
    flush();
    pc_gpu_backend->keep(x0, y0, x1, y1);
    if (again.ops != NULL) {
        again_log(&(Op) { .op = OP_KEEP, .at = { x0, y0, x1, y1 } });
    }
    q->textured = 2;
}

/* --smooth-text: one letter of the font (texels u0, v0 to u1, v1, inclusive)
 * is drawn from its enlarged picture: textured 5. */
static int smooth_text(void) { return pc_letters_on && scale > 1 && !exactColours; }

static void letter(PcGlPrim* q, int u0, int v0, int u1, int v1)
{
    if (smooth_text() && q->textured == 1 && q->texDepth == 0 && q->texPageX == PC_FONT_X && q->texPageY == 0
        && u0 % PC_LETTER == 0 && v0 % PC_LETTER == 0 && u1 - u0 == PC_LETTER - 1 && v1 - v0 == PC_LETTER - 1
        && v1 < PC_FONT_H && u1 < PC_FONT_W && pc_letters_texture() != 0) {
        q->textured = 5;
        primTex = pc_letters_texture();
        primRep[0] = (uint16_t)u0;
        primRep[1] = (uint16_t)v0;
        primRep[2] = PC_FONT_W;
        primRep[3] = PC_FONT_H;
    }
    /* the status display's digits (832) and its captions and letters (864): textured 6 */
    if (smooth_text() && q->textured == 1 && q->texDepth == 0 && q->texPageX == PC_STATUS_X && q->texPageY == 0
        && q->clutY == 223 && ((q->clutX == 832 && v1 < 12 && u1 < 144) || (q->clutX == 864 && (v1 < 9 || (v0 >= 75 && v1 < 96))))
        && pc_letters_status(u0, v0, u1 - u0 + 1, v1 - v0 + 1) != 0) {
        q->textured = 6;
        primTex = pc_letters_status(u0, v0, u1 - u0 + 1, v1 - v0 + 1);
        primRep[0] = (uint16_t)u0;
        primRep[1] = (uint16_t)v0;
        primRep[2] = (uint16_t)(u1 - u0 + 1);
        primRep[3] = (uint16_t)(v1 - v0 + 1);
    }
}

/* Whether to read a primitive's texels at the target's resolution. */
static int hires_wanted(const PcGlPrim* p)
{
    return (scale > 1 || pc_hud_on) && p->textured && p->texDepth == 2 && p->texWinMaskX == 0 && p->texWinMaskY == 0;
}
static PC_HOST int movieW, movieH;
static PC_HOST GLint uFilter, uRefPal, uRepTex, uHires, uScaleI, uMovieVram, uMovieOrigin, uVram, uTexWin, uPass, uExact, uCopyVram, uCopyRect, uCopyScale, uCopyExact, uMaskSource;

static const char* const drawVs =
    "#version 330 core\n"
    "layout(location = 0) in vec2 pos;\n"
    "layout(location = 1) in vec2 texel;\n"
    "layout(location = 2) in vec3 colour;\n"
    "layout(location = 3) in uvec4 page;\n"
    "layout(location = 4) in uvec4 info;\n"
    "layout(location = 5) in uvec4 rep;\n"
    "layout(location = 6) in float depthQ;\n"
    "noperspective out vec3 uvq;\n"
    "noperspective out vec3 col;\n"
    "flat out uvec4 fPage;\n"
    "flat out uvec4 fInfo;\n"
    "flat out uvec4 fRep;\n"
    "void main() {\n"
    /* VRAM row y is target row y (row 0 at the bottom of GL's frame): the
     * target reads like the VRAM. Half a pixel: see the file comment. */
    /* In perspective: what is linear on the screen is value / depth. */
    "    bool persp = (info.y & 4u) != 0u;\n"
    /* Depth: 0 the nearest the GTE projects (q 2), 1 endlessly far. What is
     * tested counts as a little nearer (some 2 units and 0.1 %): corners are
     * whole numbers, and what is painted on a wall may lie just behind it. */
    "    float near = (info.y & 16u) != 0u ? depthQ * (1.001 + depthQ / 256.0) : depthQ;\n"
    "    gl_Position = vec4((pos + 0.5) / vec2(512.0, 256.0) - 1.0, persp ? 1.0 - clamp(near, 0.0, 2.0) / 2.0 : 0.0, 1.0);\n"
    "    uvq = persp ? vec3(texel * depthQ, depthQ) : vec3(texel, 1.0);\n"
    "    col = persp ? colour * depthQ : colour;\n"
    "    fPage = page; fInfo = info; fRep = rep;\n"
    "}\n";

static const char* const drawFs =
    "#version 330 core\n"
    "uniform usampler2D vram;\n"
    "uniform ivec4 texWin;\n" /* mask x, mask y, offset x, offset y (8-pixel units) */
    "uniform int pass;\n"     /* 0 every texel, 1 opaque texels, 2 translucent texels */
    "uniform int exact;\n"   /* 1 PS1 colours, 2 a quarter of them (blend mode 3) */
    "uniform int smoothTex;\n" /* filtering of the game's textures: see smoothed() */
    "uniform sampler2D hires;\n" /* a copy of the target: drawn VRAM read as a texture */
    "uniform int scaleI;\n"
    "uniform sampler2D repTex;\n" /* a texture pack's image (textured 3, 4) */
    "uniform sampler2D refPal;\n" /* textured 4: the palette it was painted for */
    "noperspective in vec3 uvq;\n"
    "noperspective in vec3 col;\n"
    "flat in uvec4 fPage;\n"
    "flat in uvec4 fInfo;\n"
    "flat in uvec4 fRep;\n"
    "out vec4 outColour;\n"
    "uint at(int x, int y) { return texelFetch(vram, ivec2(x & 1023, y & 511), 0).r; }\n"
    /* The 16-bit colour of texel t (texture window applied), i its CLUT index. */
    "uint word(ivec2 t, out uint i) {\n"
    "    t &= 255;\n"
    "    t.x = (t.x & ~(texWin.x * 8)) | ((texWin.z & texWin.x) * 8);\n"
    "    t.y = (t.y & ~(texWin.y * 8)) | ((texWin.w & texWin.y) * 8);\n"
    "    int px = int(fPage.x), py = int(fPage.y) + t.y;\n"
    "    i = 0u;\n"
    "    if (fInfo.z == 0u) {\n"
    "        i = (at(px + t.x / 4, py) >> uint((t.x & 3) * 4)) & 15u;\n"
    "        return at(int(fPage.z) + int(i), int(fPage.w));\n"
    "    }\n"
    "    if (fInfo.z == 1u) {\n"
    "        i = (at(px + t.x / 2, py) >> uint((t.x & 1) * 8)) & 255u;\n"
    "        return at(int(fPage.z) + int(i), int(fPage.w));\n"
    "    }\n"
    "    return at(px + t.x, py);\n"
    "}\n"
    /* --- filtering of the game's textures. No mipmaps can exist: a texture is
     * indices in a page shared with others, coloured by any of many palettes.
     * The texels under a pixel are averaged here instead. */
    "vec3 sum = vec3(0.0);\n"
    "float cover = 0.0, best = -1.0;\n"
    "uint bestW = 0u;\n"
    "vec3 rgb8(uint w) { return vec3(float(w & 31u), float((w >> 5) & 31u), float((w >> 10) & 31u)) * 8.0; }\n"
    /* Bilinear at p: the 4 nearest texels, transparent ones left out, none
     * outside the primitive's own part of the page (fRep). */
    "void tap(vec2 p) {\n"
    "    ivec2 b = ivec2(floor(p + 0.001));\n"
    "    vec2 f = clamp(p - vec2(b), 0.0, 1.0);\n"
    "    for (int k = 0; k < 4; ++k) {\n"
    "        ivec2 o = ivec2(k & 1, k >> 1);\n"
    "        float wt = (o.x != 0 ? f.x : 1.0 - f.x) * (o.y != 0 ? f.y : 1.0 - f.y);\n"
    "        uint ik, wk = word(clamp(b + o, ivec2(fRep.xy), ivec2(fRep.zw)), ik);\n"
    "        if (wk == 0u) continue;\n"
    "        sum += wt * rgb8(wk);\n"
    "        cover += wt;\n"
    "        if (wt > best) { best = wt; bestW = wk; }\n" /* its bit 15: the heaviest texel's */
    "    }\n"
    "}\n"
    /* The pixel's footprint in texels: its long side's direction, and the
     * lengths of the long and the short side. */
    "vec2 footprint(vec2 dx, vec2 dy, out vec2 len) {\n"
    "    float a = dx.x * dx.x + dy.x * dy.x, b = dx.x * dx.y + dy.x * dy.y, c = dx.y * dx.y + dy.y * dy.y;\n"
    "    float h = (a + c) * 0.5, d = sqrt((a - c) * (a - c) * 0.25 + b * b);\n"
    "    len = sqrt(vec2(h + d, max(h - d, 0.0)));\n"
    "    vec2 dir = a >= c ? vec2(h + d - c, b) : vec2(b, h + d - a);\n"
    "    return dot(dir, dir) > 1e-12 ? normalize(dir) : vec2(1.0, 0.0);\n"
    "}\n"
    /* smoothTex: 1 bilinear or 2 trilinear, + 16 x the anisotropic samples
     * (1 none). Bilinear looks at one point; anisotropic adds points along
     * the footprint's long side; trilinear averages the whole footprint, a
     * square of its long side without anisotropic samples. Widths leave out
     * the texel a bilinear sample covers, so they start from 0. */
    "int smoothed(vec2 uvC, vec2 dx, vec2 dy) {\n"
    "    int type = smoothTex & 15, most = (smoothTex >> 4) & 31;\n"
    "    vec2 len, dir = footprint(dx, dy, len);\n"
    "    float w1 = 0.0, w2 = 0.0;\n"
    "    if (type == 2 || most > 1) w1 = sqrt(max(len.x * len.x - 1.0, 0.0));\n"
    "    if (type == 2) { float s = max(len.x / float(most), len.y); w2 = sqrt(max(s * s - 1.0, 0.0)); }\n"
    "    int n1 = min(int(ceil(w1)) + 1, type == 2 ? max(most, 5) : most), n2 = min(int(ceil(w2)) + 1, 5);\n"
    "    for (int j = 0; j < n2; ++j)\n"
    "        for (int i = 0; i < n1; ++i)\n"
    "            tap(uvC + dir * (w1 * ((float(i) + 0.5) / float(n1) - 0.5))\n"
    "                + vec2(-dir.y, dir.x) * (w2 * ((float(j) + 0.5) / float(n2) - 0.5)));\n"
    "    return n1 * n2;\n"
    "}\n"
    /* A pack's image at p (0-1), gradients dx, dy in texels. smoothTex 512:
     * the sampler has no anisotropic filtering (Vulkan), up to 16 samples of
     * a larger image are taken here. */
    "vec4 fromPack(vec2 p, vec2 dx, vec2 dy) {\n"
    "    vec2 size = vec2(fRep.zw);\n"
    "    float larger = float(textureSize(repTex, 0).x) / size.x;\n"
    "    if ((smoothTex & 512) == 0 || larger <= 1.0) return textureGrad(repTex, p, dx / size, dy / size);\n"
    "    vec2 len, dir = footprint(dx, dy, len);\n"
    "    int n = int(clamp(floor(min(len.x / max(len.y, 1e-4), len.x * larger) + 0.5), 1.0, 16.0));\n"
    "    vec2 along = dir * len.x / float(n), across = vec2(-dir.y, dir.x) * len.y;\n"
    "    vec4 total = vec4(0.0);\n"
    "    for (int i = 0; i < n; ++i)\n"
    "        total += textureGrad(repTex, p + along * (float(i) - float(n - 1) * 0.5) / size, along / size, across / size);\n"
    "    return total / float(n);\n"
    "}\n"
    /* The screen blur (pc_gpu_blur). The game lays the drawing over the
     * picture at 0, 0 (colour x 0.75), at -2, -2 (half of that, half of what
     * is there) and at 2, 2 (a quarter of it, added). Here each of the three
     * is the average of the 2 x 2 PS1 pixels around its place, so that they
     * join: the same strength, no outlines side by side. The drawing's mask
     * bit is set where something is drawn: it is how much of a pixel is
     * covered, and the colours are weighted with it already. */
    "vec4 layer(vec2 p) {\n"
    "    vec4 total = vec4(0.0);\n"
    "    for (int k = 0; k < 16; ++k) {\n"
    "        vec2 o = (vec2(float(k & 3), float(k >> 2)) - 1.5) * 0.5;\n"
    "        o.x *= float(fPage.z) / 256.0;\n"
    "        vec2 at = clamp(p + o, vec2(0.0), vec2(319.99, 223.99));\n"
    "        total += texelFetch(hires, ivec2((vec2(fPage.xy) + at) * float(scaleI)), 0);\n"
    "    }\n"
    "    return total / 16.0;\n"
    "}\n"
    "vec4 blurred(vec2 p) {\n"
    "    vec2 d = vec2(2.0 * float(fPage.z) / 256.0, 2.0);\n"
    "    vec4 a = layer(p), b = layer(p + d), c = layer(p - d);\n"
    "    vec3 sum = a.rgb * 0.75 * (1.0 - 0.5 * b.a) + b.rgb * 0.375 + c.rgb * 0.1875;\n"
    "    return vec4(sum, (1.0 - a.a) * (1.0 - 0.5 * b.a));\n"
    "}\n"
    "void main() {\n"
    "    if ((fInfo.y & 8u) != 0u) { outColour = blurred(uvq.xy + 0.5); return; }\n"
    "    vec3 dX = dFdx(uvq), dY = dFdy(uvq), c = col;\n" /* before any discard: for the pack's mipmaps */
    "    vec2 uv = uvq.xy, duvX = dX.xy, duvY = dY.xy;\n"
    "    bool persp = (fInfo.y & 4u) != 0u;\n"
    "    if (persp) {\n"
    "        float w = 1.0 / max(uvq.z, 1e-6);\n"
    "        uv *= w; c *= w;\n"
    "        duvX = (duvX - uv * dX.z) * w; duvY = (duvY - uv * dY.z) * w;\n"
    "    }\n"
    /* Depth only: not where the texture has a hole, nor right beside one. */
    "    if (pass == 3) {\n"
    "        uint i;\n"
    "        for (int k = 0; k < 4 && fInfo.x != 0u; ++k)\n"
    "            if (word(ivec2(clamp(floor(uv + 0.001) + vec2(k & 1, k >> 1), vec2(fRep.xy), vec2(fRep.zw))), i) == 0u) discard;\n"
    "        outColour = vec4(0.0);\n"
    "        return;\n"
    "    }\n"
    "    c = floor(c + 0.001);\n"
    "    uint mask = fInfo.w;\n"
    /* The texel of the native pixel this pixel is part of: uv at that
     * pixel's centre. At scale 1 that is this pixel; at higher scales the
     * pixels near a primitive's top-left edges would otherwise read the
     * texel before its first one (seams between the tiles of a picture). */
    "    vec2 nat = gl_FragCoord.xy / float(scaleI);\n"
    "    vec2 off = (floor(nat) + 0.5 - nat) * float(scaleI);\n"
    "    vec2 uvN = floor(uv + duvX * off.x + duvY * off.y + 0.001);\n"
    "    if ((fInfo.y & 6u) != 0u) uvN = floor(uv + 0.5);\n" /* a squeezed HUD part, exact corners: not on native pixels */
    "    if (fInfo.x == 1u) uvN = clamp(uvN, vec2(fRep.xy), vec2(fRep.zw));\n" /* half a pixel past the edge */
    "    if (fInfo.x != 0u) {\n"
    "        ivec2 t = ivec2(uvN) & 255;\n"
    "        t.x = (t.x & ~(texWin.x * 8)) | ((texWin.z & texWin.x) * 8);\n"
    "        t.y = (t.y & ~(texWin.y * 8)) | ((texWin.w & texWin.y) * 8);\n"
    "        int px = int(fPage.x), py = int(fPage.y) + t.y;\n"
    "        uint i;\n"
    "        uint w = word(ivec2(uvN), i);\n"
    /* Drawn VRAM at the target's resolution: which texels are transparent
     * or translucent too, or the edges keep the PS1's steps. */
    "        vec4 drawn = fInfo.x == 2u ? texelFetch(hires, ivec2((vec2(fPage.xy) + uv + 0.5) * float(scaleI)), 0) : vec4(0.0);\n"
    "        if (fInfo.x == 2u && scaleI > 1) {\n"
    "            uvec3 five = uvec3(drawn.rgb * 255.0 + 0.5) >> 3;\n"
    "            w = five.r | five.g << 5 | five.b << 10 | (drawn.a >= 0.5 ? 32768u : 0u);\n"
    "        }\n"
    "        vec3 t8 = rgb8(w);\n"
    "        if ((smoothTex & 15) != 0 && fInfo.x == 1u) {\n"
    "            int n = smoothed(uv, duvX, duvY);\n"
    "            if (cover < 0.5 * float(n)) discard;\n"
    "            w = bestW;\n"
    "            t8 = floor(sum / cover + 0.5);\n"
    "        }\n"
    "        if (w == 0u && fInfo.x < 3u) discard;\n"
    "        if (fInfo.x >= 5u) w = at(int(fPage.z) + 8, int(fPage.w));\n" /* all of a letter alike */
    "        uint stp = w >> 15;\n"
    "        if ((pass == 1 && stp != 0u) || (pass == 2 && stp == 0u)) discard;\n"
    "        if (fInfo.x >= 5u) {\n" /* a letter: how much it covers, through its palette */
    "            vec2 a = uv + 0.5 - vec2(fRep.xy);\n" /* 6: alone in its texture, its shape in green */
    "            a = fInfo.x == 5u ? vec2(fRep.xy) + clamp(a, 0.1, 11.9) : clamp(a, vec2(0.1), vec2(fRep.zw) - 0.1);\n"
    "            vec4 s = textureGrad(repTex, a / vec2(fRep.zw), duvX / vec2(fRep.zw), duvY / vec2(fRep.zw));\n"
    "            float l = s.r * 15.0;\n"
    "            if (fInfo.x == 5u ? l < 0.5 : s.g < 0.5) discard;\n"
    "            int e = max(int(l), 1);\n"
    "            vec3 low = rgb8(at(int(fPage.z) + e, int(fPage.w))), high = rgb8(at(int(fPage.z) + min(e + 1, 15), int(fPage.w)));\n"
    "            t8 = mix(low, high, clamp(l - float(e), 0.0, 1.0));\n"
    "        } else if (fInfo.x >= 3u) {\n" /* the pack's colours at the texel's place in its upload */
    "            int k = fInfo.z == 0u ? 4 : fInfo.z == 1u ? 2 : 1;\n"
    "            vec2 a = vec2(float(px * k + t.x), float(py)) + clamp(uv + 0.5 - uvN, 0.002, 0.998);\n"
    "            vec4 r = fromPack((a - vec2(fRep.xy)) / vec2(fRep.zw), duvX, duvY);\n"
    "            if (r.a < 0.5) discard;\n"
    "            vec3 c8 = r.rgb * 255.0;\n"
    "            if (fInfo.x == 4u) {\n" /* painted for another palette: tinted by this one */
    "                vec3 now = vec3(float(w & 31u), float((w >> 5) & 31u), float((w >> 10) & 31u));\n"
    "                now = now * 8.0 + floor(now / 4.0);\n"
    "                vec4 refA = texelFetch(refPal, ivec2(int(i), 0), 0);\n"
    "                if (w == 0u && refA.a >= 0.5) discard;\n" /* transparent in this palette only */
    "                vec3 ref = refA.rgb * 255.0;\n"
    "                c8 = mix(now, min(c8 * now / max(ref, vec3(1.0)), vec3(255.0)), step(vec3(0.5), ref));\n"
    "            }\n"
    "            t8 = floor(c8 * (248.0 / 255.0) + 0.5);\n" /* the native scale: 5 bits x 8 */
    "        }\n"
    "        if (fInfo.x == 2u) t8 = floor(drawn.rgb * 255.0 + 0.5);\n"
    "        c = (fInfo.y & 1u) != 0u ? t8 : min(floor(t8 * c / 128.0), vec3(255.0));\n"
    "        mask |= stp;\n"
    "    }\n"
    "    outColour = vec4(exact == 0 ? c / 255.0 : floor(c / (exact == 2 ? 32.0 : 8.0)) / 31.0, float(mask));\n"
    "}\n";

/* Uploads and copies: native VRAM pixels (15-bit) drawn into the target. */
static const char* const copyVs =
    "#version 330 core\n"
    "uniform ivec4 rect;\n" /* x, y, w, h in VRAM pixels */
    "void main() {\n"
    "    vec2 p = vec2((gl_VertexID & 1) != 0 ? 1.0 : 0.0, (gl_VertexID & 2) != 0 ? 1.0 : 0.0);\n"
    "    vec2 v = vec2(rect.xy) + p * vec2(rect.zw);\n"
    "    gl_Position = vec4(v / vec2(512.0, 256.0) - 1.0, 0.0, 1.0);\n"
    "}\n";
static const char* const copyFs =
    "#version 330 core\n"
    "uniform usampler2D vram;\n"
    "uniform int scaleD;\n"
    "uniform int exact;\n"
    "out vec4 outColour;\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy) / scaleD;\n"
    "    uint w = texelFetch(vram, ivec2(p.x & 1023, p.y & 511), 0).r;\n"
    "    vec3 c = vec3(float(w & 31u), float((w >> 5) & 31u), float((w >> 10) & 31u));\n"
    "    outColour = vec4(exact != 0 ? c / 31.0 : (c * 8.0 + floor(c / 4.0)) / 255.0, float(w >> 15));\n"
    "}\n";

/* Mask test: marks (stencil 1) the pixels whose mask bit is set, from a
 * copy of the target (a texture cannot be read while drawn into). */
static const char* const maskFs =
    "#version 330 core\n"
    "uniform sampler2D source;\n"
    "out vec4 outColour;\n"
    "void main() {\n"
    "    if (texelFetch(source, ivec2(gl_FragCoord.xy), 0).a < 0.5) discard;\n"
    "    outColour = vec4(0.0);\n"
    "}\n";
static const char* const fullVs =
    "#version 330 core\n"
    "void main() {\n"
    "    vec2 p = vec2((gl_VertexID & 1) != 0 ? 1.0 : 0.0, (gl_VertexID & 2) != 0 ? 1.0 : 0.0);\n"
    "    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

/* A 24-bit display (movies): 3 bytes per pixel packed in the 16-bit VRAM
 * rows from the display's left edge (gpu.c pc_gpu_snapshot). Drawn with
 * the target's row order: picture row y is the frame's row y. */
static const char* const movieFs =
    "#version 330 core\n"
    "uniform usampler2D vram;\n"
    "uniform ivec4 origin;\n" /* xy: the display's top left in VRAM */
    "out vec4 outColour;\n"
    "uint byteAt(int b, int y) {\n"
    "    b = b % 2048;\n"
    "    uint w = texelFetch(vram, ivec2(b / 2, y & 511), 0).r;\n"
    "    return (b & 1) != 0 ? w >> 8 : w & 255u;\n"
    "}\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "    int b = origin.x * 2 + p.x * 3, y = origin.y + p.y;\n"
    "    outColour = vec4(float(byteAt(b, y)), float(byteAt(b + 1, y)), float(byteAt(b + 2, y)), 255.0) / 255.0;\n"
    "}\n";

/* --times: the time since the last mark went to this part. The marks of one
 * picture are read when their turn in the ring comes again. */
#define MARKS 1024
#define MARK_RING 4
static PC_HOST struct MarkSet {
    GLuint query[MARKS];
    uint8_t part[MARKS];
    int count, batches;
}* marks; /* MARK_RING, heap */
static PC_HOST int markAt;

static void gl_mark(int part)
{
    struct MarkSet* m = marks + markAt;
    if (marks == NULL || m->count == MARKS) {
        return;
    }
    if (m->query[0] == 0) {
        gl_GenQueries(MARKS, m->query);
    }
    m->part[m->count] = (uint8_t)part;
    gl_QueryCounter(m->query[m->count++], GL_TIMESTAMP);
}

void pc_gpu_gl_times(void)
{
    int64_t parts[PC_TIME_PARTS] = { 0 };
    GLuint64 last = 0, at;
    if (!pc_times_on || (marks == NULL && (marks = calloc(MARK_RING, sizeof *marks)) == NULL)) {
        return;
    }
    gl_mark(PC_TIME_PICTURE);
    markAt = (markAt + 1) % MARK_RING;
    struct MarkSet* m = marks + markAt;
    for (int i = 0; i < m->count; ++i, last = at) {
        gl_GetQueryObjectui64v(m->query[i], GL_QUERY_RESULT, &at);
        parts[m->part[i]] += i > 0 ? (int64_t)(at - last) : 0;
    }
    if (m->count > 0) {
        pc_times_gpu(parts, m->batches, 0);
    }
    m->count = m->batches = 0;
    gl_mark(PC_TIME_DRAW);
}

static void gl_upload(int x, int y, int w, int h)
{
    gl_mark(PC_TIME_DRAW);
    gl_BindTexture(GL_TEXTURE_2D, vramTex);
    gl_PixelStorei(GL_UNPACK_ALIGNMENT, 2);
    gl_PixelStorei(GL_UNPACK_ROW_LENGTH, PC_VRAM_W);
    gl_TexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, GL_RED_INTEGER, GL_UNSIGNED_SHORT, &pc_vram[y][x]);
    gl_PixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    gl_mark(PC_TIME_UPLOAD);
}

static int gl_init(int s, int exact)
{
    (void)s; /* scale, set by pc_gpu_gl_init */
    static const char* const attribs[] = { "pos", "texel", "colour", "page", "info", "rep" };
    GLenum status;
    GLint format = exact ? GL_RGB5_A1 : GL_RGBA8;
    int samples = pc_gpu_gl_samples;
    drawProgram = pc_gl_program(drawVs, drawFs, attribs, 6);
    copyProgram = pc_gl_program(copyVs, copyFs, NULL, 0);
    maskProgram = pc_gl_program(fullVs, maskFs, NULL, 0);
    movieProgram = pc_gl_program(fullVs, movieFs, NULL, 0);
    if (drawProgram == 0 || copyProgram == 0 || maskProgram == 0 || movieProgram == 0) {
        return 0;
    }
    uVram = gl_GetUniformLocation(drawProgram, "vram");
    uTexWin = gl_GetUniformLocation(drawProgram, "texWin");
    uPass = gl_GetUniformLocation(drawProgram, "pass");
    uExact = gl_GetUniformLocation(drawProgram, "exact");
    uFilter = gl_GetUniformLocation(drawProgram, "smoothTex");
    uHires = gl_GetUniformLocation(drawProgram, "hires");
    uRepTex = gl_GetUniformLocation(drawProgram, "repTex");
    uRefPal = gl_GetUniformLocation(drawProgram, "refPal");
    uScaleI = gl_GetUniformLocation(drawProgram, "scaleI");
    uCopyVram = gl_GetUniformLocation(copyProgram, "vram");
    uCopyRect = gl_GetUniformLocation(copyProgram, "rect");
    uCopyScale = gl_GetUniformLocation(copyProgram, "scaleD");
    uCopyExact = gl_GetUniformLocation(copyProgram, "exact");
    uMaskSource = gl_GetUniformLocation(maskProgram, "source");
    uMovieVram = gl_GetUniformLocation(movieProgram, "vram");
    uMovieOrigin = gl_GetUniformLocation(movieProgram, "origin");

    gl_GenTextures(1, &vramTex);
    gl_BindTexture(GL_TEXTURE_2D, vramTex);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl_TexImage2D(GL_TEXTURE_2D, 0, GL_R16UI, PC_VRAM_W, PC_VRAM_H, 0, GL_RED_INTEGER, GL_UNSIGNED_SHORT, NULL);
    gl_upload(0, 0, PC_VRAM_W, PC_VRAM_H);

    gl_GenTextures(1, &target);
    gl_BindTexture(GL_TEXTURE_2D, target);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl_TexImage2D(GL_TEXTURE_2D, 0, format, PC_VRAM_W * scale, PC_VRAM_H * scale, 0, GL_RGBA, GL_UNSIGNED_BYTE,
        NULL);
    gl_GenFramebuffers(1, &flatFbo);
    gl_BindFramebuffer(GL_FRAMEBUFFER, flatFbo);
    gl_FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    targetFbo = flatFbo;
    gl_GenRenderbuffers(1, &stencilRb);
    status = GL_FRAMEBUFFER_COMPLETE;
    if (samples > 1) { /* drawn into renderbuffers of several samples, averaged into the texture */
        GLint most = 0;
        gl_GetIntegerv(GL_MAX_SAMPLES, &most);
        samples = samples > most ? most : samples;
        gl_GenFramebuffers(1, &targetFbo);
        gl_BindFramebuffer(GL_FRAMEBUFFER, targetFbo);
        gl_GenRenderbuffers(1, &colourRb);
        gl_BindRenderbuffer(GL_RENDERBUFFER, colourRb);
        gl_RenderbufferStorageMultisample(GL_RENDERBUFFER, samples, (GLenum)format, PC_VRAM_W * scale,
            PC_VRAM_H * scale);
        gl_FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, colourRb);
        gl_BindRenderbuffer(GL_RENDERBUFFER, stencilRb);
        gl_RenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_DEPTH24_STENCIL8, PC_VRAM_W * scale,
            PC_VRAM_H * scale);
        gl_FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, stencilRb);
        status = gl_CheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE || gl_GetError() == GL_OUT_OF_MEMORY) {
            pc_log("gl renderer: no anti-aliasing with %d samples (0x%X), drawn without it", samples, status);
            gl_DeleteFramebuffers(1, &targetFbo);
            gl_BindFramebuffer(GL_FRAMEBUFFER, flatFbo);
            targetFbo = flatFbo;
            samples = 0;
        }
    }
    if (targetFbo == flatFbo) {
        samples = 0;
        gl_BindRenderbuffer(GL_RENDERBUFFER, stencilRb);
        gl_RenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, PC_VRAM_W * scale, PC_VRAM_H * scale);
        gl_FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, stencilRb);
        status = gl_CheckFramebufferStatus(GL_FRAMEBUFFER);
    }
    targetSamples = samples;
    gl_Disable(GL_DITHER); /* the 5-bit target's colours are exact */
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        pc_log("gl renderer: target incomplete (0x%X)", status);
        return 0;
    }
    gl_Viewport(0, 0, PC_VRAM_W * scale, PC_VRAM_H * scale);
    gl_ClearColor(0, 0, 0, 0);
    gl_Clear(GL_COLOR_BUFFER_BIT);
    gl_GenVertexArrays(1, &emptyVao);

    gl_GenTextures(1, &tmpTex);
    gl_BindTexture(GL_TEXTURE_2D, tmpTex);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl_TexImage2D(GL_TEXTURE_2D, 0, format, PC_VRAM_W * scale, PC_VRAM_H * scale, 0, GL_RGBA, GL_UNSIGNED_BYTE,
        NULL);
    gl_GenFramebuffers(1, &tmpFbo);
    gl_BindFramebuffer(GL_FRAMEBUFFER, tmpFbo);
    gl_FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tmpTex, 0);
    gl_GenTextures(1, &hiresTex);
    gl_BindTexture(GL_TEXTURE_2D, hiresTex);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl_TexImage2D(GL_TEXTURE_2D, 0, format, PC_VRAM_W * scale, PC_VRAM_H * scale, 0, GL_RGBA, GL_UNSIGNED_BYTE,
        NULL);
    gl_GenFramebuffers(1, &hiresFbo);
    gl_BindFramebuffer(GL_FRAMEBUFFER, hiresFbo);
    gl_FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, hiresTex, 0);

    gl_GenVertexArrays(1, &vao);
    gl_GenBuffers(1, &vbo);
    gl_BindVertexArray(vao);
    gl_BindBuffer(GL_ARRAY_BUFFER, vbo);
    gl_BufferData(GL_ARRAY_BUFFER, sizeof *batch * PC_GPU_BATCH_MAX, NULL, GL_STREAM_DRAW);
    gl_EnableVertexAttribArray(0);
    gl_VertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(PcGpuVert), (void*)offsetof(PcGpuVert, x));
    gl_EnableVertexAttribArray(1);
    gl_VertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(PcGpuVert), (void*)offsetof(PcGpuVert, u));
    gl_EnableVertexAttribArray(2);
    gl_VertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, sizeof(PcGpuVert), (void*)offsetof(PcGpuVert, r));
    gl_EnableVertexAttribArray(3);
    gl_VertexAttribIPointer(3, 4, GL_UNSIGNED_SHORT, sizeof(PcGpuVert), (void*)offsetof(PcGpuVert, page));
    gl_EnableVertexAttribArray(4);
    gl_VertexAttribIPointer(4, 4, GL_UNSIGNED_SHORT, sizeof(PcGpuVert), (void*)offsetof(PcGpuVert, info));
    gl_EnableVertexAttribArray(5);
    gl_VertexAttribIPointer(5, 4, GL_UNSIGNED_SHORT, sizeof(PcGpuVert), (void*)offsetof(PcGpuVert, rep));
    gl_EnableVertexAttribArray(6);
    gl_VertexAttribPointer(6, 1, GL_FLOAT, GL_FALSE, sizeof(PcGpuVert), (void*)offsetof(PcGpuVert, q));
    gl_BindVertexArray(0);
    if (samples > 1) {
        pc_log("gl renderer: anti-aliasing, %d samples", samples);
    }
    return 1;
}

int pc_gpu_gl_init(int s, int exact)
{
    scale = s < 1 ? 1 : s > 8 ? 8 : s;
    exactColours = exact;
    batch = malloc(sizeof *batch * PC_GPU_BATCH_MAX);
    uploads = calloc(UPLOADS, sizeof *uploads);
    if (batch == NULL || uploads == NULL || !pc_gpu_backend->init(scale, exact)) {
        return 0;
    }
    cur.blend = -2; /* nothing yet */
    pc_gpu_gl_on = 1;
    /* What the VRAM already holds (the BIOS, a loaded state). */
    pc_gpu_gl_load(0, 0, PC_VRAM_W, PC_VRAM_H);
    pc_log("%s renderer: %dx%d target (scale %d)%s", pc_gpu_backend->name, PC_VRAM_W * scale, PC_VRAM_H * scale,
        scale, exact ? ", PS1 colours" : "");
    if (pc_between_on) { /* a large surface: made now, not at the first scene */
        pc_gpu_backend->stash(0, 0, 320, 240, 0);
    }
    return 1;
}

static void set_blend(int mode)
{
    if (mode < 0) {
        gl_Disable(GL_BLEND);
        return;
    }
    gl_Enable(GL_BLEND);
    /* The mask bit (alpha) is the new pixel's, as gpu.c's blend keeps it. */
    switch (mode) {
    case 0:
        /* Exact: (B + F) / 2 rounded down; the target rounds to the nearest,
         * and 0.493 keeps each half (0.5 to 30.5) just below it. */
        gl_BlendColor(exactColours ? 0.493f : 0.5f, exactColours ? 0.493f : 0.5f, exactColours ? 0.493f : 0.5f, 1.0f);
        gl_BlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
        gl_BlendFuncSeparate(GL_CONSTANT_COLOR, GL_CONSTANT_COLOR, GL_ONE, GL_ZERO);
        break;
    case 1:
        gl_BlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
        gl_BlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ZERO);
        break;
    case 2:
        gl_BlendEquationSeparate(GL_FUNC_REVERSE_SUBTRACT, GL_FUNC_ADD);
        gl_BlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ZERO);
        break;
    case 4: /* the screen blur: alpha is what stays of the picture, whose mask bit stays */
        gl_BlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
        gl_BlendFuncSeparate(GL_ONE, GL_SRC_ALPHA, GL_ZERO, GL_ONE);
        break;
    default:
        gl_BlendColor(0.25f, 0.25f, 0.25f, 1.0f);
        gl_BlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
        /* Exact: the shader's colour is a quarter already, rounded down. */
        gl_BlendFuncSeparate(exactColours ? GL_ONE : GL_CONSTANT_COLOR, GL_ONE, GL_ONE, GL_ZERO);
        break;
    }
}

static void bind_target(void)
{
    gl_BindFramebuffer(GL_FRAMEBUFFER, targetFbo);
    gl_Viewport(0, 0, PC_VRAM_W * scale, PC_VRAM_H * scale);
}

/* Before a batch with the mask test: stencil 1 where the target's mask bit
 * is set, inside the scissor (x, y, w, h in target pixels); the batch then
 * draws where the stencil is 0. */
static void mask_prepass(int x, int y, int w, int h, int setMask)
{
    gl_BindFramebuffer(GL_READ_FRAMEBUFFER, targetFbo);
    gl_BindFramebuffer(GL_DRAW_FRAMEBUFFER, tmpFbo);
    gl_Disable(GL_SCISSOR_TEST);
    gl_BlitFramebuffer(x, y, x + w, y + h, x, y, x + w, y + h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    bind_target();
    gl_Enable(GL_SCISSOR_TEST);
    gl_Scissor(x, y, w, h);
    gl_StencilMask(0xFF);
    gl_ClearStencil(0);
    gl_Clear(GL_STENCIL_BUFFER_BIT);
    gl_Enable(GL_STENCIL_TEST);
    gl_StencilFunc(GL_ALWAYS, 1, 0xFF);
    gl_StencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
    gl_ColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    gl_Disable(GL_BLEND);
    gl_UseProgram(maskProgram);
    gl_ActiveTexture(GL_TEXTURE0);
    gl_BindTexture(GL_TEXTURE_2D, tmpTex);
    gl_Uniform1i(uMaskSource, 0);
    gl_BindVertexArray(emptyVao);
    gl_DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    gl_ColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    /* The batch: where no mask bit; if it sets the bit, its pixels are
     * protected from the batch's later primitives too, as on the PS1. */
    gl_StencilFunc(GL_EQUAL, 0, 0xFF);
    gl_StencilOp(GL_KEEP, GL_KEEP, setMask ? GL_INCR : GL_KEEP);
}

static void gl_draw(const PcGpuBatch* b, const PcGpuVert* v, int count)
{
    int sx = b->clip[0] * scale, sy = b->clip[1] * scale;
    int sw = (b->clip[2] - b->clip[0] + 1) * scale, sh = (b->clip[3] - b->clip[1] + 1) * scale;
    int exactBlended = exactColours && b->blend == 3 ? 2 : exactColours;
    if (marks != NULL) {
        ++marks[markAt].batches;
    }
    if (b->blend == 4) {
        gl_mark(PC_TIME_DRAW);
    }
    if (b->checkMask) {
        mask_prepass(sx, sy, sw, sh, b->setMask);
    }
    bind_target();
    gl_Enable(GL_SCISSOR_TEST);
    gl_Scissor(sx, sy, sw, sh);
    gl_UseProgram(drawProgram);
    gl_ActiveTexture(GL_TEXTURE0);
    gl_BindTexture(GL_TEXTURE_2D, vramTex);
    gl_Uniform1i(uVram, 0);
    gl_Uniform1i(uExact, exactColours);
    gl_Uniform1i(uFilter, pc_gpu_gl_filter | pc_gpu_gl_aniso << 4);
    gl_Uniform1i(uScaleI, scale);
    gl_ActiveTexture(GL_TEXTURE1);
    gl_BindTexture(GL_TEXTURE_2D, hiresTex);
    gl_Uniform1i(uHires, 1);
    gl_ActiveTexture(GL_TEXTURE2);
    gl_BindTexture(GL_TEXTURE_2D, b->repTex);
    gl_Uniform1i(uRepTex, 2);
    gl_ActiveTexture(GL_TEXTURE3);
    gl_BindTexture(GL_TEXTURE_2D, b->refPal);
    gl_Uniform1i(uRefPal, 3);
    gl_ActiveTexture(GL_TEXTURE0);
    gl_Uniform4i(uTexWin, b->texWin[0], b->texWin[1], b->texWin[2], b->texWin[3]);
    gl_BindVertexArray(vao);
    gl_BindBuffer(GL_ARRAY_BUFFER, vbo);
    gl_BufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)(sizeof *v * (size_t)count), v);
    if (b->depth != 0) {
        gl_Enable(GL_DEPTH_TEST);
        gl_DepthFunc(GL_LEQUAL);
        gl_DepthMask(b->depth == 1);
        if (b->depthClear) {
            gl_Clear(GL_DEPTH_BUFFER_BIT);
        }
    }
    if (b->depth == 1) {
        gl_ColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        gl_Uniform1i(uPass, 3);
        set_blend(-1);
        gl_DrawArrays(GL_TRIANGLES, 0, count);
        gl_ColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    } else if (b->twoPass) {
        gl_Uniform1i(uPass, 1);
        set_blend(-1);
        gl_DrawArrays(GL_TRIANGLES, 0, count);
        gl_Uniform1i(uExact, exactBlended);
        gl_Uniform1i(uPass, 2);
        set_blend(b->blend);
        gl_DrawArrays(GL_TRIANGLES, 0, count);
    } else {
        gl_Uniform1i(uExact, exactBlended);
        gl_Uniform1i(uPass, 0);
        set_blend(b->blend);
        gl_DrawArrays(GL_TRIANGLES, 0, count);
    }
    gl_BindVertexArray(0);
    gl_Disable(GL_SCISSOR_TEST);
    gl_Disable(GL_BLEND);
    gl_Disable(GL_STENCIL_TEST);
    gl_Disable(GL_DEPTH_TEST);
    if (b->blend == 4) {
        gl_mark(PC_TIME_BLUR);
    }
}

static PC_HOST int depthNext, depthKnown; /* the depth is to be cleared; has been drawn */

static void flush(void)
{
    if (batchCount == 0) {
        return;
    }
    if (cur.clip[2] >= cur.clip[0] && cur.clip[3] >= cur.clip[1]) {
        cur.depthClear = cur.depth == 1 && depthNext;
        if (cur.depthClear) {
            depthNext = 0;
            depthKnown = 1;
        }
        pc_gpu_backend->draw(&cur, batch, batchCount);
        if (again.ops != NULL) {
            again_log(&(Op) { .op = OP_DRAW, .b = cur, .count = batchCount });
        }
    }
    batchCount = 0;
    cur.repTex = 0;
    cur.refPal = 0;
}

static uint32_t tile_bits(int x0, int y0, int x1, int y1)
{
    uint32_t bits = 0;
    int tx, ty;
    if (x1 < x0 || y1 < y0) {
        return 0;
    }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= PC_VRAM_W) x1 = PC_VRAM_W - 1;
    if (y1 >= PC_VRAM_H) y1 = PC_VRAM_H - 1;
    for (ty = y0 / 256; ty <= y1 / 256; ++ty) {
        for (tx = x0 / 64; tx <= x1 / 64; ++tx) {
            bits |= 1u << (ty * 16 + tx);
        }
    }
    return bits;
}

void pc_gpu_gl_dirty(int x0, int y0, int x1, int y1)
{
    dirtyTiles |= tile_bits(x0, y0, x1, y1);
    pc_letters_dirty(x0, y0, x1, y1);
}

/* Before a textured primitive: the tiles it samples, refreshed if the
 * native VRAM changed there (what is queued is drawn first, with the
 * texture it was queued with). */
static void refresh_textures(const PcGlPrim* p)
{
    int widthWords = p->texDepth == 0 ? 64 : p->texDepth == 1 ? 128 : 256;
    int clutLen = p->texDepth == 0 ? 16 : p->texDepth == 1 ? 256 : 0;
    uint32_t need = 0, hit;
    int x = p->texPageX;
    /* The page may wrap at the VRAM's right edge. */
    need |= tile_bits(x, p->texPageY, x + widthWords - 1, p->texPageY + 255);
    if (x + widthWords > PC_VRAM_W) {
        need |= tile_bits(0, p->texPageY, x + widthWords - PC_VRAM_W - 1, p->texPageY + 255);
    }
    if (clutLen > 0) {
        need |= tile_bits(p->clutX, p->clutY & 511, p->clutX + clutLen - 1, p->clutY & 511);
    }
    hit = need & dirtyTiles;
    if (hit & again.read & ~again.pictures) {
        again.whole = 0; /* a texture replaced within the picture */
    }
    again.read |= need;
    if (hit == 0) {
        return;
    }
    flush();
    for (int t = 0; t < 32; ++t) {
        if (hit & (1u << t)) {
            again_load((t % 16) * 64, (t / 16) * 256, 64, 256, 1);
            pc_gpu_backend->upload((t % 16) * 64, (t / 16) * 256, 64, 256);
        }
    }
    dirtyTiles &= ~hit;
}

void pc_gpu_gl_depth_begin(void)
{
    flush();
    depthNext = 1;
    depthKnown = 0;
}

int pc_gpu_gl_depth_known(void)
{
    flush();
    return depthKnown;
}

static void begin(const PcGlPrim* p, int verts)
{
    int blend = p->semi ? p->blendMode : -1;
    int twoPass = p->semi && p->textured && !p->blur;
    int texWin[4] = { p->texWinMaskX, p->texWinMaskY, p->texWinOffX, p->texWinOffY };
    int clip[4] = { p->clipX0, p->clipY0, p->clipX1, p->clipY1 };
    unsigned rep = p->textured >= 3 ? primTex : 0, pal = p->textured == 4 ? primPal : 0;
    if (p->textured) {
        refresh_textures(p);
    }
    if (batchCount + verts > PC_GPU_BATCH_MAX || blend != cur.blend || twoPass != cur.twoPass
        || (rep != 0 && cur.repTex != 0 && rep != cur.repTex) || (pal != 0 && cur.refPal != 0 && pal != cur.refPal)
        || p->checkMask != cur.checkMask || (p->checkMask && p->setMask != cur.setMask)
        || p->depth != cur.depth || memcmp(texWin, cur.texWin, sizeof texWin) != 0 || memcmp(clip, cur.clip, sizeof clip) != 0) {
        flush();
        cur.blend = blend;
        cur.twoPass = twoPass;
        cur.depth = p->depth;
        cur.checkMask = p->checkMask;
        cur.setMask = p->setMask;
        memcpy(cur.texWin, texWin, sizeof texWin);
        memcpy(cur.clip, clip, sizeof clip);
    }
    if (rep != 0) {
        cur.repTex = rep;
    }
    if (pal != 0) {
        cur.refPal = pal;
    }
}

static void put(const PcGlPrim* p, float x, float y, float u, float v, int r, int g, int b)
{
    PcGpuVert* o = &batch[batchCount++];
    /* A pixel's left edge is at x + 0.5 here (see the vertex shader). */
    int squeeze = p->hud && !(p->hudSpan && (x <= (float)p->spanX0 || x + 0.5f >= (float)(p->spanX0 + 320)));
    o->x = squeeze ? p->hudAt + (x + 0.5f - p->hudAt) * p->hudScale - 0.5f : x;
    o->y = y;
    /* the picture behind, copied in place: the same pixels, squeezed too */
    o->u = squeeze && p->textured == 2 ? u + (o->x - x) : u;
    o->v = v;
    o->r = (float)r;
    o->g = (float)g;
    o->b = (float)b;
    o->q = 1.0f;
    o->page[0] = (uint16_t)p->texPageX;
    o->page[1] = (uint16_t)p->texPageY;
    o->page[2] = (uint16_t)p->clutX;
    o->page[3] = (uint16_t)p->clutY;
    o->info[0] = (uint16_t)p->textured;
    o->info[1] = (uint16_t)(p->raw | (p->hud ? 2 : 0) | (p->blur ? 8 : 0));
    o->info[2] = (uint16_t)p->texDepth;
    o->info[3] = (uint16_t)p->setMask;
    if (p->textured >= 3) {
        memcpy(o->rep, primRep, sizeof primRep);
    } else {
        memcpy(o->rep, primBox, sizeof primBox);
    }
    if (batchMid != NULL) {
        PcGpuVert* m = &batchMid[batchCount - 1];
        *m = *o;
        m->x += shiftX;
        m->y += shiftY;
        batchFrom[batchCount - 1] = shiftFrom;
    }
}

/* --in-between: what is put next goes halfway as the corner a does, or
 * between a and b (at: 0-1). */
static void shift_as(const PcGlVertex* a, const PcGlVertex* b, float at)
{
    shiftX = shiftY = 0;
    shiftFrom = 0;
    if (batchMid != NULL && a != NULL && (a->mid.from | b->mid.from) != 0) {
        float ax = a->mid.from != 0 ? a->mid.x - (float)a->x : 0, ay = a->mid.from != 0 ? a->mid.y - (float)a->y : 0;
        float bx = b->mid.from != 0 ? b->mid.x - (float)b->x : 0, by = b->mid.from != 0 ? b->mid.y - (float)b->y : 0;
        shiftX = ax + (bx - ax) * at;
        shiftY = ay + (by - ay) * at;
        shiftFrom = a->mid.from != 0 ? a->mid.from : b->mid.from;
    }
}

/* VS_GL_TRACE=FRAME (QA): log each triangle and rectangle of that frame. */
static int trace_on(void)
{
    static PC_HOST long at = -2;
    if (at == -2) {
        const char* e = getenv("VS_GL_TRACE");
        at = e != NULL ? atol(e) : -1;
    }
    return at >= 0 && pc_frames_shown() == at;
}

static int min3(int a, int b, int c) { return a < b ? (a < c ? a : c) : (b < c ? b : c); }
static int max3(int a, int b, int c) { return a > b ? (a > c ? a : c) : (b > c ? b : c); }

/* A triangle's corner, at its exact place and in perspective if that is
 * known (pc_steady.h): there a whole number is a pixel's left edge. */
static void corner(const PcGlPrim* p, const PcGlVertex* a)
{
    if (p->steady) {
        put(p, a->fx - 0.5f, a->fy - 0.5f, (float)a->u, (float)a->v, a->r, a->g, a->b);
        batch[batchCount - 1].q = a->q;
        batch[batchCount - 1].info[1] |= p->depth == 2 ? 4 | 16 : 4;
        if (batchMid != NULL) {
            PcGpuVert* m = &batchMid[batchCount - 1];
            *m = batch[batchCount - 1];
            batchFrom[batchCount - 1] = a->mid.from;
            if (a->mid.from != 0) {
                m->x = a->mid.x - 0.5f;
                m->y = a->mid.y - 0.5f;
                m->q = a->mid.q;
            }
        }
    } else {
        shift_as(a, a, 0);
        put(p, (float)a->x, (float)a->y, (float)a->u, (float)a->v, a->r, a->g, a->b);
        shift_as(NULL, NULL, 0);
    }
}

/* Half of an upright rectangle (corners a, b, c). A polygon's pixels are the
 * ones whose top left corner is inside, so at a higher scale its sides run
 * through the middle of its outer pixels: a fade over the whole picture left
 * half a pixel of it uncovered at the top and the left. Its sides go to the
 * pixels' outer edges, as a rectangle command's (box()); the texture and the
 * colours go on to there as they are inside. */
static void put_upright(const PcGlPrim* p, const PcGlVertex* const t[3])
{
    float value[3][5], at[5];
    float ax = (float)(t[1]->x - t[0]->x), ay = (float)(t[1]->y - t[0]->y);
    float bx = (float)(t[2]->x - t[0]->x), by = (float)(t[2]->y - t[0]->y), area = ax * by - ay * bx;
    if (area == 0.0f) {
        return;
    }
    for (int i = 0; i < 3; ++i) {
        float v[5] = { (float)t[i]->u, (float)t[i]->v, (float)t[i]->r, (float)t[i]->g, (float)t[i]->b };
        memcpy(value[i], v, sizeof v);
    }
    for (int i = 0; i < 3; ++i) {
        for (int k = 0; k < 5; ++k) { /* half a pixel up and left along its slope */
            float b = value[1][k] - value[0][k], c = value[2][k] - value[0][k];
            at[k] = value[i][k] - 0.5f * (b * (by - bx) + c * (ax - ay)) / area;
        }
        shift_as(t[i], t[i], 0);
        put(p, (float)t[i]->x - 0.5f, (float)t[i]->y - 0.5f, at[0], at[1], 0, 0, 0);
        PcGpuVert* o = &batch[batchCount - 1];
        for (int pass = 0; pass < (batchMid != NULL ? 2 : 1); ++pass) {
            o->r = fminf(fmaxf(at[2], 0.0f), 255.0f);
            o->g = fminf(fmaxf(at[3], 0.0f), 255.0f);
            o->b = fminf(fmaxf(at[4], 0.0f), 255.0f);
            o = &batchMid[batchCount - 1];
        }
        shift_as(NULL, NULL, 0);
    }
}

/* Moves the sides of the triangle just put out by a quarter of a PS1 pixel.
 * Surfaces that only meet once rounded to whole pixels (a wall behind a door
 * frame) would show a thin gap at their exact places. The texture and the
 * colours go on into the rim as they are inside: they don't stretch. */
static void widen(PcGpuVert t[3])
{
    float nx[3], ny[3], x[3], y[3], value[3][6];
    float ax = t[1].x - t[0].x, ay = t[1].y - t[0].y, bx = t[2].x - t[0].x, by = t[2].y - t[0].y;
    float area = ax * by - ay * bx, longest = 0.0f;
    for (int i = 0; i < 3; ++i) {
        const PcGpuVert* n = &t[(i + 1) % 3];
        float dx = n->x - t[i].x, dy = n->y - t[i].y, length = sqrtf(dx * dx + dy * dy);
        if (length == 0.0f || area == 0.0f) {
            return;
        }
        longest = length > longest ? length : longest;
        nx[i] = (area < 0.0f ? -dy : dy) / length;
        ny[i] = (area < 0.0f ? dx : -dx) / length;
        /* what is linear on the screen (the vertex shader) */
        float v[6] = { t[i].q, t[i].u * t[i].q, t[i].v * t[i].q, t[i].r * t[i].q, t[i].g * t[i].q, t[i].b * t[i].q };
        memcpy(value[i], v, sizeof v);
    }
    for (int i = 0; i < 3; ++i) {
        int j = (i + 2) % 3;
        float d = 1.0f + nx[i] * nx[j] + ny[i] * ny[j];
        float k = 0.25f / (d > 0.25f ? d : 0.25f); /* a sharp corner moves 1 pixel at most */
        x[i] = (nx[i] + nx[j]) * k;
        y[i] = (ny[i] + ny[j]) * k;
    }
    for (int i = 0; i < 3; ++i) {
        t[i].x += x[i];
        t[i].y += y[i];
        if (fabsf(area) < longest) { /* thinner than a pixel: no telling */
            continue;
        }
        float b = (x[i] * by - y[i] * bx) / area, c = (y[i] * ax - x[i] * ay) / area, v[6];
        for (int k = 0; k < 6; ++k) {
            v[k] = value[i][k] + b * (value[1][k] - value[0][k]) + c * (value[2][k] - value[0][k]);
        }
        if (v[0] < t[i].q * 0.5f) {
            continue;
        }
        t[i].q = v[0];
        t[i].u = v[1] / v[0];
        t[i].v = v[2] / v[0];
        t[i].r = fminf(fmaxf(v[3] / v[0], 0.0f), 255.0f);
        t[i].g = fminf(fmaxf(v[4] / v[0], 0.0f), 255.0f);
        t[i].b = fminf(fmaxf(v[5] / v[0], 0.0f), 255.0f);
    }
}

void pc_gpu_gl_triangle(const PcGlPrim* p, const PcGlVertex* a, const PcGlVertex* b, const PcGlVertex* c)
{
    PcGlPrim q = *p;
    int src[4];
    if (p->textured) {
        triangle_box(p, min3(a->u, b->u, c->u), min3(a->v, b->v, c->v), max3(a->u, b->u, c->u), max3(a->v, b->v, c->v));
        /* a tile's far row and column belong to another tile (seams) */
        primBox[0] += p->tileU < 0;
        primBox[1] += p->tileV < 0;
        if (p->tileU > 0) {
            primBox[2] = (uint16_t)(max3(a->u, b->u, c->u) - 1);
        }
        if (p->tileV > 0) {
            primBox[3] = (uint16_t)(max3(a->v, b->v, c->v) - 1);
        }
        int drawn = rtt_check(p, min3(a->u, b->u, c->u), min3(a->v, b->v, c->v), max3(a->u, b->u, c->u),
            max3(a->v, b->v, c->v), src);
        if (p->depth == 1) { /* the game's own texels say where it has holes */
        } else if (drawn && hires_wanted(p)) {
            hires_source(&q, src);
        } else if (!drawn && pc_texpack_on) {
            replace_texture(&q, src);
        }
        if (p->depth != 1) {
            letter(&q, min3(a->u, b->u, c->u), min3(a->v, b->v, c->v), max3(a->u, b->u, c->u) - 1,
                max3(a->v, b->v, c->v) - 1);
        }
    }
    p = &q;
    mark_blocks(min3(a->x, b->x, c->x) < p->clipX0 ? p->clipX0 : min3(a->x, b->x, c->x),
        min3(a->y, b->y, c->y) < p->clipY0 ? p->clipY0 : min3(a->y, b->y, c->y),
        max3(a->x, b->x, c->x) > p->clipX1 ? p->clipX1 : max3(a->x, b->x, c->x),
        max3(a->y, b->y, c->y) > p->clipY1 ? p->clipY1 : max3(a->y, b->y, c->y), 1);
    int minX = a->x < b->x ? (a->x < c->x ? a->x : c->x) : (b->x < c->x ? b->x : c->x);
    int maxX = a->x > b->x ? (a->x > c->x ? a->x : c->x) : (b->x > c->x ? b->x : c->x);
    int minY = a->y < b->y ? (a->y < c->y ? a->y : c->y) : (b->y < c->y ? b->y : c->y);
    int maxY = a->y > b->y ? (a->y > c->y ? a->y : c->y) : (b->y > c->y ? b->y : c->y);
    if (maxX - minX > 1023 || maxY - minY > 511) {
        return; /* as the hardware (gpu.c) */
    }
    if (trace_on()) {
        pc_log("gl trace: tri tex %d page %d,%d d%d clut %d,%d  (%d,%d %d,%d) (%d,%d %d,%d) (%d,%d %d,%d) depth %d q %.3f %.3f %.3f",
            p->textured, p->texPageX, p->texPageY, p->texDepth, p->clutX, p->clutY, a->x, a->y, a->u, a->v,
            b->x, b->y, b->u, b->v, c->x, c->y, c->u, c->v, p->depth, (double)a->q, (double)b->q, (double)c->q);
    }
    begin(p, 3);
    if (p->upright) {
        const PcGlVertex* t[3] = { a, b, c };
        put_upright(p, t);
        return;
    }
    corner(p, a);
    corner(p, b);
    corner(p, c);
    if (p->steady && !p->semi) { /* see-through ones would blend twice where they overlap */
        widen(&batch[batchCount - 3]);
        if (batchMid != NULL) {
            widen(&batchMid[batchCount - 3]);
        }
    }
}

/* A w x h box at x, y (texels from u, v), as two triangles. The corners
 * sit half a pixel out so the shifted pixel centres land on whole texels. */
static void box(const PcGlPrim* p, int x, int y, int w, int h, int u, int v, int r, int g, int b)
{
    float x0 = (float)x - 0.5f, y0 = (float)y - 0.5f, x1 = x0 + (float)w, y1 = y0 + (float)h;
    float u0 = (float)u - 0.5f, v0 = (float)v - 0.5f, u1 = u0 + (float)w, v1 = v0 + (float)h;
    begin(p, 6);
    put(p, x0, y0, u0, v0, r, g, b);
    put(p, x1, y0, u1, v0, r, g, b);
    put(p, x0, y1, u0, v1, r, g, b);
    put(p, x1, y0, u1, v0, r, g, b);
    put(p, x1, y1, u1, v1, r, g, b);
    put(p, x0, y1, u0, v1, r, g, b);
}

void pc_gpu_gl_rect(const PcGlPrim* p, const PcGlVertex* a, int w, int h)
{
    if (w > 0 && h > 0) {
        PcGlPrim q = *p;
        int src[4];
        if (p->textured) {
            set_box(a->u, a->v, a->u + w - 1, a->v + h - 1);
            int drawn = rtt_check(p, a->u, a->v, a->u + w - 1, a->v + h - 1, src);
            if (drawn && hires_wanted(p)) {
                hires_source(&q, src);
            } else if (!drawn && pc_texpack_on) {
                replace_texture(&q, src);
            }
            letter(&q, a->u, a->v, a->u + w - 1, a->v + h - 1);
        }
        p = &q;
        mark_blocks(a->x < p->clipX0 ? p->clipX0 : a->x, a->y < p->clipY0 ? p->clipY0 : a->y,
            a->x + w - 1 > p->clipX1 ? p->clipX1 : a->x + w - 1, a->y + h - 1 > p->clipY1 ? p->clipY1 : a->y + h - 1, 1);
        if (trace_on()) {
            pc_log("gl trace: rect tex %d page %d,%d d%d clut %d,%d  (%d,%d %d,%d) %dx%d", p->textured,
                p->texPageX, p->texPageY, p->texDepth, p->clutX, p->clutY, a->x, a->y, a->u, a->v, w, h);
        }
        shift_as(a, a, 0);
        box(p, a->x, a->y, w, h, a->u, a->v, a->r, a->g, a->b);
        shift_as(NULL, NULL, 0);
    }
}

int pc_gpu_gl_blurs(void) { return scale > 1 && !exactColours; }

void pc_gpu_gl_blur(const PcGlPrim* p, int x, int y)
{
    PcGlPrim q = *p;
    int src[4] = { p->texPageX, p->texPageY, p->texPageX + 319, p->texPageY + 223 };
    hires_source(&q, src);
    q.blur = q.semi = 1;
    q.blendMode = 4;
    q.clutX = 256 * 4 * pc_aspect_h / (3 * pc_aspect_w); /* as wide as high in a wide picture */
    set_box(0, 0, 319, 223);
    mark_blocks(x, y, x + 319, y + 223, 1);
    box(&q, x, y, 320, 224, 0, 0, 128, 128, 128);
}

void pc_gpu_gl_line(const PcGlPrim* p, const PcGlVertex* a, const PcGlVertex* b)
{
    int dx = b->x - a->x, dy = b->y - a->y;
    int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
    int steps = adx > ady ? adx : ady;
    PcGlPrim q = *p;
    if (adx > 1023 || ady > 511) {
        return;
    }
    q.textured = 0;
    if (smooth_text() && steps > 0) {
        /* one PS1 pixel wide, whatever the direction, on the screen */
        float wide = p->hud ? 1.0f : 3.0f * (float)pc_aspect_w / (4.0f * (float)pc_aspect_h);
        float len = hypotf((float)dx * wide, (float)dy), nx = -(float)dy / len * 0.5f / wide,
              ny = (float)dx * wide / len * 0.5f;
        /* both end pixels are part of it: half a pixel further */
        float ex = (float)dx / len * 0.5f, ey = (float)dy / len * 0.5f;
        float x0 = (float)a->x - ex, y0 = (float)a->y - ey, x1 = (float)b->x + ex, y1 = (float)b->y + ey;
        mark_blocks((a->x < b->x ? a->x : b->x) - 1, (a->y < b->y ? a->y : b->y) - 1,
            (a->x > b->x ? a->x : b->x) + 1, (a->y > b->y ? a->y : b->y) + 1, 1);
        begin(&q, 6);
        for (int i = 0; i < 6; ++i) { /* two triangles */
            int end = i == 1 || i == 3 || i == 4;
            float side = i == 0 || i == 1 || i == 3 ? 1.0f : -1.0f;
            const PcGlVertex* e = end ? b : a;
            shift_as(a, b, (float)end);
            put(&q, (end ? x1 : x0) + nx * side, (end ? y1 : y0) + ny * side, 0, 0, e->r, e->g, e->b);
        }
        shift_as(NULL, NULL, 0);
        return;
    }
    for (int i = 0; i <= steps; ++i) { /* gpu.c draw_line's pixels */
        int x = steps ? a->x + (dx * i + (dx >= 0 ? steps / 2 : -steps / 2)) / steps : a->x;
        int y = steps ? a->y + (dy * i + (dy >= 0 ? steps / 2 : -steps / 2)) / steps : a->y;
        int r = steps ? a->r + (b->r - a->r) * i / steps : a->r;
        int g = steps ? a->g + (b->g - a->g) * i / steps : a->g;
        int bl = steps ? a->b + (b->b - a->b) * i / steps : a->b;
        shift_as(a, b, steps ? (float)i / (float)steps : 0);
        box(&q, x, y, 1, 1, 0, 0, r, g, bl);
    }
    shift_as(NULL, NULL, 0);
}

/* One thing drawn, as it was given to the backend. */
/* Pixels sent over textures the picture was drawn with (a palette that
 * glows): drawing it again needs the old ones, then these in their turn. */
static void again_load(int x, int y, int w, int h, int tile)
{
    if (again.ops == NULL) {
        return;
    }
    if (again.whole && (tile_bits(x, y, x + w - 1, y + h - 1) & again.read & (tile ? ~again.pictures : ~0u))) {
        if (again.pixelCount + 2 * w * h > AGAIN_PIXELS) {
            again.whole = 0;
        } else {
            uint16_t* p = again.pixels + again.pixelCount;
            again_log(&(Op) { .op = OP_LOAD, .at = { x, y, w, h, again.pixelCount } });
            for (int i = 0; i < h; ++i) {
                memcpy(p + i * w, again.had + (y + i) * PC_VRAM_W + x, (size_t)w * 2);
                memcpy(p + (h + i) * w, &pc_vram[y + i][x], (size_t)w * 2);
            }
            again.pixelCount += 2 * w * h;
            ++again.loads;
        }
    }
    for (int i = 0; i < h; ++i) {
        memcpy(again.had + (y + i) * PC_VRAM_W + x, &pc_vram[y + i][x], (size_t)w * 2);
    }
}

/* One load's pixels into the texture copy: what was there, or what came. */
static void put_load(const Op* o, int came)
{
    const int* at = o->at;
    const uint16_t* p = again.pixels + at[4] + (came ? at[2] * at[3] : 0);
    for (int i = 0; i < at[3]; ++i) {
        memcpy(&pc_vram[at[1] + i][at[0]], p + i * at[2], (size_t)at[2] * 2);
    }
    pc_gpu_backend->upload(at[0], at[1], at[2], at[3]);
}

static void again_log(const Op* op)
{
    const int* at = op->at;
    int area[4] = { at[0], at[1], at[0] + at[2] - 1, at[1] + at[3] - 1 };
    Op* o = &again.ops[again.count];
    if (again.count == OPS || again.verts + op->count > AGAIN_VERTS) {
        again.whole = 0;
        again.late = 1;
        return;
    }
    ++again.count;
    *o = *op;
    if (op->op == OP_KEEP || op->op == OP_LOAD) {
        return;
    }
    if (op->op == OP_DRAW) {
        o->first = again.verts;
        memcpy(again.now + again.verts, batch, sizeof *batch * (size_t)op->count);
        memcpy(again.mid + again.verts, batchMid, sizeof *batch * (size_t)op->count);
        memcpy(again.from + again.verts, batchFrom, sizeof *batchFrom * (size_t)op->count);
        again.verts += op->count;
        memcpy(area, op->b.clip, sizeof area);
    } else if (op->op == OP_MOVE) {
        area[0] = at[2];
        area[1] = at[3];
        area[2] = at[2] + at[4] - 1;
        area[3] = at[3] + at[5] - 1;
    }
    memcpy(o->area, area, sizeof area);
    again.late |= area[2] >= again.stash[0] && area[0] < again.stash[0] + again.stash[2] && area[3] >= again.stash[1]
               && area[1] < again.stash[1] + again.stash[3];
}

int pc_gpu_gl_between_late(void)
{
    flush();
    return again.late;
}

void pc_gpu_gl_between_begin(void)
{
    flush();
    if (pc_between_on && again.ops == NULL) {
        batchMid = malloc(PC_GPU_BATCH_MAX * sizeof *batchMid);
        batchFrom = malloc(PC_GPU_BATCH_MAX * sizeof *batchFrom);
        again.now = malloc(AGAIN_VERTS * sizeof *again.now);
        again.mid = malloc(AGAIN_VERTS * sizeof *again.mid);
        again.from = malloc(AGAIN_VERTS * sizeof *again.from);
        again.ops = malloc(OPS * sizeof *again.ops);
        again.had = malloc(PC_VRAM_W * PC_VRAM_H * 2);
        again.pixels = malloc(AGAIN_PIXELS * 2);
        if (!batchMid || !batchFrom || !again.now || !again.mid || !again.from || !again.ops || !again.had || !again.pixels) {
            pc_log("in-between pictures: no memory");
            pc_between_on = 0;
            return;
        }
        memcpy(again.had, pc_vram, PC_VRAM_W * PC_VRAM_H * 2);
    }
    again.count = again.verts = again.pixelCount = again.loads = 0;
    again.whole = 1;
    again.read = 0;
}

int pc_gpu_gl_between(int x, int y, int w, int h, int whole)
{
    static PC_HOST PcGpuVert* v;
    static PC_HOST uint32_t now;
    static PC_HOST int check = -1;
    static PC_HOST uint16_t* vram; /* the VRAM itself, while the loads are replayed */
    PcGpuVert which = { 0 }; /* QA (VS_BETWEEN_CHECK): what has no place halfway */
    float area[3] = { 0 }, most = 0;
    int some = 0;
    if (check < 0) {
        check = getenv("VS_BETWEEN_CHECK") != NULL;
    }
    flush();
    if (now != tile_bits(x, y, x + w - 1, y + h - 1)) {
        again.pictures = now | tile_bits(x, y, x + w - 1, y + h - 1); /* both buffers */
        now = tile_bits(x, y, x + w - 1, y + h - 1);
    }
    if (again.ops == NULL || (v == NULL && (v = malloc(PC_GPU_BATCH_MAX * sizeof *v)) == NULL) || !again.whole
        || again.verts == 0) {
        return 0;
    }
    /* What is drawn elsewhere (a texture moved on, a drawing of the scene for
     * an effect) stays as it is. */
    for (int i = 0; i < again.count; ++i) {
        Op* o = &again.ops[i];
        const int* a = o->area;
        o->elsewhere = o->op != OP_KEEP && o->op != OP_LOAD && (a[2] < x || a[0] >= x + w || a[3] < y || a[1] >= y + h);
        if (o->op != OP_KEEP && o->op != OP_LOAD && !o->elsewhere && (a[0] < x || a[2] >= x + w || a[1] < y || a[3] >= y + h)) {
            return 0;
        }
    }
    if ((again.loads != 0 && vram == NULL && (vram = malloc(PC_VRAM_W * PC_VRAM_H * 2)) == NULL)
        || !pc_gpu_backend->stash(x, y, w, h, 0)) {
        return 0;
    }
    again.stash[0] = x;
    again.stash[1] = y;
    again.stash[2] = w;
    again.stash[3] = h;
    again.late = 0;
    if (again.loads != 0) {
        memcpy(vram, pc_vram, PC_VRAM_W * PC_VRAM_H * 2);
        for (int i = again.count - 1; i >= 0; --i) {
            if (again.ops[i].op == OP_LOAD) {
                put_load(&again.ops[i], 0);
            }
        }
    }
    for (int i = 0; i < again.count; ++i) {
        const Op* o = &again.ops[i];
        const int* at = o->at;
        uint32_t last = 0;
        int use = 0;
        float dx = 0, dy = 0;
        if (o->elsewhere) {
            continue;
        }
        switch (o->op) {
        case OP_FILL:
            pc_gpu_backend->fill(at[0], at[1], at[2], at[3], o->colour[0], o->colour[1], o->colour[2]);
            break;
        case OP_KEEP:
            pc_gpu_backend->keep(at[0], at[1], at[2], at[3]);
            break;
        case OP_LOAD:
            put_load(o, 1);
            break;
        case OP_MOVE:
            pc_gpu_backend->move(at[0], at[1], at[2], at[3], at[4], at[5]);
            break;
        case OP_DRAW:
            for (int k = 0; k < o->count; ++k) {
                uint32_t from = again.from[o->first + k];
                if (from != last) {
                    last = from;
                    use = !whole && pc_between_use_corner(from, &dx, &dy);
                }
                v[k] = use ? again.mid[o->first + k] : again.now[o->first + k];
                if (use) {
                    v[k].x += dx;
                    v[k].y += dy;
                }
                some |= use;
                if (check && !whole && k % 3 == 2) {
                    const PcGpuVert* c = &v[k - 2];
                    float size = fabsf((c[1].x - c[0].x) * (c[2].y - c[0].y) - (c[1].y - c[0].y) * (c[2].x - c[0].x)) / 2;
                    int hud = (from & 0x40000000u) != 0 || (c->info[1] & 2);
                    area[hud ? 2 : use] += size;
                    if (size > most && !use && !hud) {
                        most = size;
                        which = *c;
                    }
                }
            }
            pc_gpu_backend->draw(&o->b, v, o->count);
            break;
        }
    }
    if (again.loads != 0) {
        memcpy(pc_vram, vram, PC_VRAM_W * PC_VRAM_H * 2);
    }
    if (check && !whole) {
        pc_log("between: %ld still: %.1f %% of %.0f (HUD %.0f), most %.0f at %.0f,%.0f tex %d page %d,%d clut %d,%d", pc_frames_shown(),
            (double)(area[0] * 100 / (area[0] + area[1] + 1)), (double)(area[0] + area[1]), (double)area[2], (double)most, (double)(which.x - (float)x),
            (double)(which.y - (float)y), which.info[0], which.page[0], which.page[1], which.page[2], which.page[3]);
    }
    return 1 + some;
}

void pc_gpu_gl_between_end(void)
{
    pc_gpu_backend->stash(again.stash[0], again.stash[1], again.stash[2], again.stash[3], 1);
}

static PC_HOST GLuint stashFbo, stashRb;

static int gl_stash(int x, int y, int w, int h, int back)
{
    static PC_HOST int stashW, stashH;
    gl_Disable(GL_SCISSOR_TEST);
    if (w > stashW || h > stashH) {
        if (stashFbo == 0) {
            gl_GenFramebuffers(1, &stashFbo);
            gl_GenRenderbuffers(1, &stashRb);
        }
        stashW = w;
        stashH = h;
        gl_BindFramebuffer(GL_FRAMEBUFFER, stashFbo);
        gl_BindRenderbuffer(GL_RENDERBUFFER, stashRb);
        gl_RenderbufferStorageMultisample(GL_RENDERBUFFER, targetSamples, exactColours ? GL_RGB5_A1 : GL_RGBA8,
            w * scale, h * scale);
        gl_FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, stashRb);
        if (gl_CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE || gl_GetError() == GL_OUT_OF_MEMORY) {
            stashW = stashH = 0;
            return 0;
        }
    }
    x *= scale;
    y *= scale;
    w *= scale;
    h *= scale;
    gl_BindFramebuffer(GL_READ_FRAMEBUFFER, back ? stashFbo : targetFbo);
    gl_BindFramebuffer(GL_DRAW_FRAMEBUFFER, back ? targetFbo : stashFbo);
    if (back) {
        gl_BlitFramebuffer(0, 0, w, h, x, y, x + w, y + h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    } else {
        gl_BlitFramebuffer(x, y, x + w, y + h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    gl_BindFramebuffer(GL_FRAMEBUFFER, 0);
    return 1;
}

static void gl_fill(int x, int y, int w, int h, float r, float g, float b)
{
    bind_target();
    gl_Enable(GL_SCISSOR_TEST);
    gl_Scissor(x * scale, y * scale, w * scale, h * scale);
    gl_ClearColor(r, g, b, 0.0f);
    gl_Clear(GL_COLOR_BUFFER_BIT);
    gl_Disable(GL_SCISSOR_TEST);
}

void pc_gpu_gl_fill(int x, int y, int w, int h, uint32_t rgb24)
{
    float r = (float)(rgb24 & 0xFF), g = (float)((rgb24 >> 8) & 0xFF), b = (float)((rgb24 >> 16) & 0xFF);
    if (w <= 0 || h <= 0) {
        return;
    }
    flush();
    mark_blocks(x, y, x + w - 1, y + h - 1, 0);
    if (exactColours) { /* 5 bits, as gpu.c's fill */
        r = (float)((int)r >> 3) * (255.0f / 31.0f);
        g = (float)((int)g >> 3) * (255.0f / 31.0f);
        b = (float)((int)b >> 3) * (255.0f / 31.0f);
    }
    pc_gpu_backend->fill(x, y, w, h, r / 255.0f, g / 255.0f, b / 255.0f);
    if (again.ops != NULL) {
        again_log(&(Op) { .op = OP_FILL, .at = { x, y, w, h }, .colour = { r / 255.0f, g / 255.0f, b / 255.0f } });
    }
}

static void gl_copy(int x, int y, int w, int h)
{
    bind_target();
    gl_UseProgram(copyProgram);
    gl_ActiveTexture(GL_TEXTURE0);
    gl_BindTexture(GL_TEXTURE_2D, vramTex);
    gl_Uniform1i(uCopyVram, 0);
    gl_Uniform4i(uCopyRect, x, y, w, h);
    gl_Uniform1i(uCopyScale, scale);
    gl_Uniform1i(uCopyExact, exactColours);
    gl_Disable(GL_BLEND);
    gl_BindVertexArray(emptyVao);
    gl_DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    gl_BindVertexArray(0);
}

/* The native VRAM's pixels into the texture copy and the target. */
static void copy_native(int x, int y, int w, int h)
{
    again_load(x, y, w, h, 0);
    pc_gpu_backend->upload(x, y, w, h);
    pc_gpu_backend->copy(x, y, w, h);
}

void pc_gpu_gl_load(int x, int y, int w, int h)
{
    int x1 = x + w > PC_VRAM_W ? PC_VRAM_W : x + w, y1 = y + h > PC_VRAM_H ? PC_VRAM_H : y + h;
    if (x < 0 || y < 0 || x1 <= x || y1 <= y) {
        return;
    }
    flush();
    for (int i = 0; i < again.count && again.whole; ++i) { /* pixels into the picture */
        const Op* o = &again.ops[i];
        again.whole = o->op == OP_KEEP || o->op == OP_LOAD || x > o->area[2] || x1 <= o->area[0] || y > o->area[3] || y1 <= o->area[1];
    }
    mark_blocks(x, y, x1 - 1, y1 - 1, 0);
    remember_upload(x, y, x1 - x, y1 - y);
    copy_native(x, y, x1 - x, y1 - y);
}

void pc_gpu_gl_reload(void)
{
    if (!pc_gpu_gl_on) {
        return;
    }
    flush();
    again.whole = 0;
    pc_between_forget();
    memset(drawnBlocks, 0, sizeof drawnBlocks);
    for (int i = 0; i < UPLOADS; ++i) { /* those the loaded VRAM still holds stay known */
        const Upload* u = &uploads[i];
        if (u->used && pc_texpack_hash(u->x, u->y, u->w, u->h) != u->hash) {
            forget_upload(i);
        }
    }
    dirtyTiles = 0;
    copy_native(0, 0, PC_VRAM_W, PC_VRAM_H);
}

static void gl_move(int sx, int sy, int dx, int dy, int w, int h)
{
    /* Through the temporary target: the regions may overlap. */
    gl_BindFramebuffer(GL_READ_FRAMEBUFFER, targetFbo);
    gl_BindFramebuffer(GL_DRAW_FRAMEBUFFER, tmpFbo);
    gl_BlitFramebuffer(sx * scale, sy * scale, (sx + w) * scale, (sy + h) * scale, 0, 0, w * scale, h * scale,
        GL_COLOR_BUFFER_BIT, GL_NEAREST);
    gl_BindFramebuffer(GL_READ_FRAMEBUFFER, tmpFbo);
    gl_BindFramebuffer(GL_DRAW_FRAMEBUFFER, targetFbo);
    gl_BlitFramebuffer(0, 0, w * scale, h * scale, dx * scale, dy * scale, (dx + w) * scale, (dy + h) * scale,
        GL_COLOR_BUFFER_BIT, GL_NEAREST);
    gl_BindFramebuffer(GL_FRAMEBUFFER, 0);
}

/* The target's area copied for the shader (textured 2). */
static void gl_keep(int x0, int y0, int x1, int y1)
{
    gl_BindFramebuffer(GL_READ_FRAMEBUFFER, targetFbo);
    gl_BindFramebuffer(GL_DRAW_FRAMEBUFFER, hiresFbo);
    gl_Disable(GL_SCISSOR_TEST);
    gl_BlitFramebuffer(x0 * scale, y0 * scale, (x1 + 1) * scale, (y1 + 1) * scale, x0 * scale, y0 * scale,
        (x1 + 1) * scale, (y1 + 1) * scale, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    gl_BindFramebuffer(GL_FRAMEBUFFER, 0);
}

void pc_gpu_gl_move(int sx, int sy, int dx, int dy, int w, int h)
{
    if (w <= 0 || h <= 0 || sx + w > PC_VRAM_W || sy + h > PC_VRAM_H || dx + w > PC_VRAM_W
        || dy + h > PC_VRAM_H) {
        pc_gpu_gl_load(dx, dy, w, h); /* wrapping copy: the native result */
        return;
    }
    flush();
    pc_gpu_backend->move(sx, sy, dx, dy, w, h);
    if (again.ops != NULL) {
        again_log(&(Op) { .op = OP_MOVE, .at = { sx, sy, dx, dy, w, h } });
    }
    mark_blocks(dx, dy, dx + w - 1, dy + h - 1, 1); /* the scaled pixels moved with it */
}

void pc_gpu_gl_finish(unsigned* fbo, int* s)
{
    flush();
    if (smooth_text()) {
        pc_letters_prepare();
    }
    *s = scale;
    if (pc_gpu_backend != &pc_gpu_backend_gl) {
        *fbo = 0;
        return;
    }
    gl_mark(PC_TIME_DRAW);
    if (targetFbo != flatFbo) {
        gl_BindFramebuffer(GL_READ_FRAMEBUFFER, targetFbo);
        gl_BindFramebuffer(GL_DRAW_FRAMEBUFFER, flatFbo);
        gl_Disable(GL_SCISSOR_TEST);
        gl_BlitFramebuffer(0, 0, PC_VRAM_W * scale, PC_VRAM_H * scale, 0, 0, PC_VRAM_W * scale, PC_VRAM_H * scale,
            GL_COLOR_BUFFER_BIT, GL_NEAREST);
        gl_BindFramebuffer(GL_FRAMEBUFFER, 0);
    }
    *fbo = flatFbo;
}

static int gl_read(int x, int y, int w, int h, uint8_t* rgba)
{
    gl_BindFramebuffer(GL_READ_FRAMEBUFFER, flatFbo);
    gl_PixelStorei(GL_PACK_ALIGNMENT, 1);
    gl_ReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    gl_BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    return gl_GetError() == GL_NO_ERROR;
}

void pc_gpu_gl_movie(int x, int y, int w, int h, unsigned* fbo)
{
    flush();
    /* The native VRAM is the truth: refresh every changed tile. */
    for (int t = 0; t < 32; ++t) {
        if (dirtyTiles & (1u << t)) {
            gl_upload((t % 16) * 64, (t / 16) * 256, 64, 256);
        }
    }
    dirtyTiles = 0;
    if (movieFbo == 0) {
        gl_GenTextures(1, &movieTex);
        gl_GenFramebuffers(1, &movieFbo);
    }
    if (w != movieW || h != movieH) {
        gl_BindTexture(GL_TEXTURE_2D, movieTex);
        gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        gl_TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        gl_BindFramebuffer(GL_FRAMEBUFFER, movieFbo);
        gl_FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, movieTex, 0);
        movieW = w;
        movieH = h;
    }
    gl_BindFramebuffer(GL_FRAMEBUFFER, movieFbo);
    gl_Viewport(0, 0, w, h);
    gl_Disable(GL_SCISSOR_TEST);
    gl_Disable(GL_BLEND);
    gl_UseProgram(movieProgram);
    gl_ActiveTexture(GL_TEXTURE0);
    gl_BindTexture(GL_TEXTURE_2D, vramTex);
    gl_Uniform1i(uMovieVram, 0);
    gl_Uniform4i(uMovieOrigin, x, y, 0, 0);
    gl_BindVertexArray(emptyVao);
    gl_DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    gl_BindVertexArray(0);
    gl_BindFramebuffer(GL_FRAMEBUFFER, 0);
    *fbo = movieFbo;
}

static unsigned gl_texture(const void* rgba, int pitch, int w, int h, int sharp)
{
    GLuint tex = 0;
    gl_GenTextures(1, &tex);
    gl_BindTexture(GL_TEXTURE_2D, tex);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, sharp ? GL_NEAREST : GL_LINEAR_MIPMAP_LINEAR);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, sharp ? GL_NEAREST : GL_LINEAR);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl_PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    gl_PixelStorei(GL_UNPACK_ROW_LENGTH, pitch / 4);
    gl_TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    gl_PixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    if (!sharp) {
        /* Filtered: mipmaps and the GPU's highest anisotropy (GL 4.6 or
         * EXT_texture_filter_anisotropic, same enums; 0 when neither). */
        GLfloat aniso = 0;
        gl_GenerateMipmap(GL_TEXTURE_2D);
        gl_GetFloatv(0x84FF /* MAX_TEXTURE_MAX_ANISOTROPY */, &aniso);
        while (gl_GetError() != GL_NO_ERROR) {
        }
        if (aniso > 1) {
            static PC_HOST int told;
            gl_TexParameterf(GL_TEXTURE_2D, 0x84FE /* TEXTURE_MAX_ANISOTROPY */, aniso);
            if (!told) {
                told = 1;
                pc_log("texpack: larger images: mipmaps, anisotropic filtering x%g", (double)aniso);
            }
        }
    }
    return tex;
}

const PcGpuBackend pc_gpu_backend_gl = { "gl", gl_init, gl_upload, gl_copy, gl_draw, gl_fill, gl_keep, gl_move,
    gl_texture, gl_stash, gl_read };
