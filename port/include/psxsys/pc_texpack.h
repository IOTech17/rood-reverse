#ifndef PC_TEXPACK_H
#define PC_TEXPACK_H

/* Texture dump and replacement for the GL renderer (texpack.c).
 *
 * A texture is named by what it holds, never by where it sits: the content
 * hash of the upload it was loaded with (the game loads a texture page or
 * a character's texture as one upload), the content hash of its CLUT (4
 * and 8-bit textures) and its depth:
 *
 *     <hash>-<clut hash>-<4|8|16>.png     (clut hash 0 for 16-bit)
 *
 * the image being the whole upload decoded with that CLUT (texel 0 is
 * transparent: alpha 0). Dumping writes each new texture once; a pack
 * holds images of the same names at any size (2x, 4x...), whose colours
 * replace the texels' (alpha < 0.5 is transparent; the texel's own
 * semi-transparency bit still decides its blending).
 *
 * The game shades a room by drawing its pages with many palettes (one
 * Rue Vermillion page: 120). An image for all of them is named
 *
 *     <hash>-<clut hash>-<4|8>-all.png
 *
 * after the palette it was painted for, which must be in the pack as
 * palettes/<clut hash>.png (the dump writes every palette there); with any
 * other palette each texel is tinted by (its colour in that palette) /
 * (its colour in the painted one). An exact name wins over "-all". */

#include <stdint.h>

/* Set when a dump or pack directory is given. */
extern int pc_texpack_on;

/* --texture-dump DIR, --texture-pack DIR (NULL: unchanged). */
void pc_texpack_dirs(const char* dump, const char* pack);

/* The GL texture replacing the texture of the upload (x, y, w, h in VRAM
 * words, content hash) read at depth (0 4-bit, 1 8-bit, 2 16-bit) with the
 * CLUT at (clutX, clutY); 0 when the pack has none. *palette: for a
 * "-all" image, the GL texture of the palette it was painted for, else 0.
 * Dumps it on first sight. Needs the current GL context. */
unsigned pc_texpack_find(int x, int y, int w, int h, uint64_t hash, int depth, int clutX, int clutY,
    unsigned* palette);

/* The name (without .png) of that texture. */
void pc_texpack_name(char* out, int size, uint64_t hash, int depth, int clutX, int clutY);

/* Content hash of VRAM words (rows of w words from x, y). */
uint64_t pc_texpack_hash(int x, int y, int w, int h);

#endif
