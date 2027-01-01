/* OpenGL renderer (port/src/gpu_gl.c): draws every primitive, fill, upload
 * and copy of the software GPU (gpu.c) again into an RGBA8 target of the
 * VRAM's size times a scale. The software GPU stays the truth for the
 * game (its VRAM reads, save states, headless runs): the target is only
 * what the window shows. Textures are decoded from a 16-bit copy of the
 * native VRAM, refreshed per 64x256 tile when a draw samples a changed one.
 */
#pragma once

#include "pc_between.h"

#include <stdint.h>

/* A vertex as gpu.c decodes it (drawing offset added). */
typedef struct {
    int x, y;
    int r, g, b;
    int u, v;
    float fx, fy, q; /* with PcGlPrim.steady: the exact place, H / depth */
    PcBetween mid;   /* --in-between: as fx, fy or x, y (from 0: where it is) */
} PcGlVertex;

/* The primitive and the drawing state it is drawn with. */
typedef struct {
    int textured, raw, semi, gouraud;
    int clutX, clutY;
    int texPageX, texPageY, texDepth, blendMode;
    int texWinMaskX, texWinMaskY, texWinOffX, texWinOffY; /* 8-pixel units */
    int clipX0, clipY0, clipX1, clipY1;                   /* inclusive */
    int setMask, checkMask;
    /* A HUD part (pc_hud.h): its x squeezed towards hudAt by hudScale. */
    int hud;
    float hudAt, hudScale;
    /* An upright flat bar of it: sides at the picture's edges (spanX0, + 320)
     * or past them stay there. */
    int hudSpan, spanX0;
    /* A flat upright picture tile: the way u and v go (-1, 0, 1) to the right
     * and down, to its far texels, which the PS1 never shows. */
    int tileU, tileV;
    int upright; /* half of an upright rectangle: drawn to its pixels' outer edges */
    int blur;   /* the screen blur as one piece (pc_gpu_blur) */
    int steady; /* its corners' exact places are known (pc_steady.h) */
    int depth;  /* the room's: 1 its depth only, 2 where nothing of it is nearer */
} PcGlPrim;

/* Set while the renderer runs (gpu.c then calls the functions below). */
extern int pc_gpu_gl_on;
/* --texture-filter: 0 off, 1 bilinear, 2 trilinear; --anisotropy: its samples
 * along slanted surfaces, 1 none (gpu_gl.c smoothed()). */
extern int pc_gpu_gl_filter;
extern int pc_gpu_gl_aniso;
/* --antialias N: samples per pixel at the edges of polygons (0 none). */
extern int pc_gpu_gl_samples;

/* Starts the renderer in the current GL context at scale (1-8); exact: PS1
 * colours (--ps1-colours: 15-bit, blended as the software GPU does). 0 on failure. */
int pc_gpu_gl_init(int scale, int exact);

/* Before the triangles with depth 1; after them: whether there were any. */
void pc_gpu_gl_depth_begin(void);
int pc_gpu_gl_depth_known(void);
void pc_gpu_gl_triangle(const PcGlPrim* p, const PcGlVertex* a, const PcGlVertex* b, const PcGlVertex* c);
void pc_gpu_gl_line(const PcGlPrim* p, const PcGlVertex* a, const PcGlVertex* b);
void pc_gpu_gl_rect(const PcGlPrim* p, const PcGlVertex* a, int w, int h);
/* Whether the screen blur is drawn as one piece: above scale 1, without PS1
 * colours. Then: over the picture at x, y, from the drawing at p's page. */
int pc_gpu_gl_blurs(void);
void pc_gpu_gl_blur(const PcGlPrim* p, int x, int y);
void pc_gpu_gl_fill(int x, int y, int w, int h, uint32_t rgb24);
/* After the native VRAM received an upload: the same pixels into the target. */
void pc_gpu_gl_load(int x, int y, int w, int h);
/* The whole native VRAM was replaced (a save state was loaded). */
void pc_gpu_gl_reload(void);
void pc_gpu_gl_move(int sx, int sy, int dx, int dy, int w, int h);
/* The native VRAM changed in [x0..x1] x [y0..y1] (textures to refresh). */
void pc_gpu_gl_dirty(int x0, int y0, int x1, int y1);

/* Draws what is queued; then the target's framebuffer and its scale, for
 * the presentation of the display area. */
void pc_gpu_gl_finish(unsigned* fbo, int* scale);
void pc_gpu_gl_times(void); /* --times: the picture is complete */

/* A 24-bit display (movies) at VRAM (x, y), w x h pixels, decoded from the
 * native VRAM into a picture; its framebuffer (rows as the target's). */
void pc_gpu_gl_movie(int x, int y, int w, int h, unsigned* fbo);

/* Editor: the texture pack name (pc_texpack.h) of the texels u0..u1,
 * v0..v1 of a page (VRAM x, y; depth 0-2) with a CLUT; 0 when they do not
 * lie in one intact upload. */
int pc_gpu_gl_texture_name(int pageX, int pageY, int depth, int clutX, int clutY, int u0, int v0, int u1, int v1,
    char* out, int size);

/* QA (VS_GL_COMPARE=rttN:PREFIX): the last frame a primitive read drawn VRAM. */
extern long pc_gpu_gl_rtt_frame;

/* QA (gpu_selftest.c): the same test primitives through both renderers,
 * compared and logged; the VRAM corner they use is restored. */
void pc_gpu_selftest(void);
