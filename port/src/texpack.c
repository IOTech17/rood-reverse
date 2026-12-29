/* Texture dump and replacement: see pc_texpack.h. */
#include "pc_texpack.h"
#include "pc_gl.h"
#include "pc_gpu.h"
#include "pc_platform.h"

#include <SDL3/SDL.h>
#include <stdlib.h>
#include <string.h>

PC_HOST int pc_texpack_on;
static PC_HOST char dumpDir[512], packDir[512];

/* The textures seen: key -> GL texture (0: none in the pack). */
#define SLOTS 16384
typedef struct {
    uint64_t key;
    unsigned tex;
    int used;
} Slot;
static PC_HOST Slot* slots;
static PC_HOST int slotCount, fullWarned;

void pc_texpack_dirs(const char* dump, const char* pack)
{
    if (dump != NULL) {
        SDL_strlcpy(dumpDir, dump, sizeof dumpDir);
        SDL_CreateDirectory(dumpDir);
    }
    if (pack != NULL) {
        SDL_strlcpy(packDir, pack, sizeof packDir);
    }
    pc_texpack_on = dumpDir[0] != 0 || packDir[0] != 0;
}

/* FNV-1a over 16-bit words, 64-bit. */
static uint64_t mix(uint64_t h, uint16_t w)
{
    h = (h ^ (w & 0xFF)) * 0x100000001B3ull;
    return (h ^ (w >> 8)) * 0x100000001B3ull;
}

uint64_t pc_texpack_hash(int x, int y, int w, int h)
{
    uint64_t r = 0xCBF29CE484222325ull;
    r = mix(r, (uint16_t)w);
    r = mix(r, (uint16_t)h);
    for (int j = 0; j < h; ++j) {
        const uint16_t* row = &pc_vram[(y + j) & (PC_VRAM_H - 1)][0];
        for (int i = 0; i < w; ++i) {
            r = mix(r, row[(x + i) & (PC_VRAM_W - 1)]);
        }
    }
    return r;
}

static uint64_t clut_hash(int depth, int clutX, int clutY)
{
    return depth == 2 ? 0 : pc_texpack_hash(clutX, clutY, depth == 0 ? 16 : 256, 1);
}

static void make_name(char* out, int size, uint64_t hash, uint64_t clut, int depth)
{
    SDL_snprintf(out, (size_t)size, "%016llx-%016llx-%d", (unsigned long long)hash, (unsigned long long)clut,
        depth == 0 ? 4 : depth == 1 ? 8 : 16);
}

/* The upload decoded as RGBA (texel 0 transparent), (w << (2 - depth)) x h. */
static uint8_t* decode(int x, int y, int w, int h, int depth, int clutX, int clutY, int* outW)
{
    int k = depth == 0 ? 4 : depth == 1 ? 2 : 1, tw = w * k;
    uint8_t* rgba = malloc((size_t)tw * (size_t)h * 4);
    if (rgba == NULL) {
        return NULL;
    }
    for (int j = 0; j < h; ++j) {
        const uint16_t* row = &pc_vram[(y + j) & (PC_VRAM_H - 1)][0];
        for (int i = 0; i < tw; ++i) {
            uint16_t word = row[(x + i / k) & (PC_VRAM_W - 1)], c;
            uint8_t* o = &rgba[((size_t)j * (size_t)tw + (size_t)i) * 4];
            if (depth == 0) {
                c = pc_vram[clutY & (PC_VRAM_H - 1)][(clutX + ((word >> ((i & 3) * 4)) & 15)) & (PC_VRAM_W - 1)];
            } else if (depth == 1) {
                c = pc_vram[clutY & (PC_VRAM_H - 1)][(clutX + ((word >> ((i & 1) * 8)) & 255)) & (PC_VRAM_W - 1)];
            } else {
                c = word;
            }
            o[0] = (uint8_t)(((c & 31) << 3) | ((c & 31) >> 2));
            o[1] = (uint8_t)((((c >> 5) & 31) << 3) | (((c >> 5) & 31) >> 2));
            o[2] = (uint8_t)((((c >> 10) & 31) << 3) | (((c >> 10) & 31) >> 2));
            o[3] = c == 0 ? 0 : 255;
        }
    }
    *outW = tw;
    return rgba;
}

static void dump(const char* name, int x, int y, int w, int h, int depth, int clutX, int clutY)
{
    char path[700];
    int tw;
    uint8_t* rgba;
    SDL_Surface* s;
    SDL_snprintf(path, sizeof path, "%s/%s.png", dumpDir, name);
    if (SDL_GetPathInfo(path, NULL)) {
        return; /* already dumped (an earlier run) */
    }
    rgba = decode(x, y, w, h, depth, clutX, clutY, &tw);
    if (rgba == NULL) {
        return;
    }
    s = SDL_CreateSurfaceFrom(tw, h, SDL_PIXELFORMAT_RGBA32, rgba, tw * 4);
    if (s != NULL) {
        if (!SDL_SavePNG(s, path)) {
            pc_log("texpack: cannot write %s: %s", path, SDL_GetError());
        }
        SDL_DestroySurface(s);
    }
    free(rgba);
}

/* An image at the upload's own size (tw x h texels) is drawn sharp, as the
 * game; a larger one is filtered. */
static unsigned load(const char* name, int tw, int h)
{
    char path[700];
    SDL_Surface *s, *rgba;
    GLuint tex = 0;
    SDL_snprintf(path, sizeof path, "%s/%s.png", packDir, name);
    if (!SDL_GetPathInfo(path, NULL)) {
        return 0;
    }
    s = SDL_LoadPNG(path);
    if (s == NULL) {
        pc_log("texpack: cannot read %s: %s", path, SDL_GetError());
        return 0;
    }
    rgba = SDL_ConvertSurface(s, SDL_PIXELFORMAT_RGBA32);
    SDL_DestroySurface(s);
    if (rgba == NULL) {
        return 0;
    }
    gl_GenTextures(1, &tex);
    gl_BindTexture(GL_TEXTURE_2D, tex);
    {
        GLint filter = rgba->w == tw && rgba->h == h ? GL_NEAREST : GL_LINEAR;
        gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    }
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl_PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    gl_PixelStorei(GL_UNPACK_ROW_LENGTH, rgba->pitch / 4);
    gl_TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, rgba->w, rgba->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba->pixels);
    gl_PixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    pc_log("texpack: %s.png (%dx%d) replaces a texture", name, rgba->w, rgba->h);
    SDL_DestroySurface(rgba);
    return tex;
}

unsigned pc_texpack_find(int x, int y, int w, int h, uint64_t hash, int depth, int clutX, int clutY)
{
    uint64_t clut = clut_hash(depth, clutX, clutY);
    uint64_t key = hash ^ (clut * 0x9E3779B97F4A7C15ull) ^ (uint64_t)(depth + 1);
    char name[64];
    Slot* e;
    if (slots == NULL) {
        slots = calloc(SLOTS, sizeof *slots);
        if (slots == NULL) {
            return 0;
        }
    }
    for (size_t i = (size_t)(key % SLOTS);; i = (i + 1) % SLOTS) {
        e = &slots[i];
        if (!e->used || e->key == key) {
            break;
        }
    }
    if (e->used) {
        return e->tex;
    }
    if (slotCount >= SLOTS * 3 / 4) {
        if (!fullWarned) {
            fullWarned = 1;
            pc_log("texpack: more than %d textures seen; no more are dumped or replaced", slotCount);
        }
        return 0;
    }
    e->used = 1;
    e->key = key;
    ++slotCount;
    make_name(name, sizeof name, hash, clut, depth);
    if (dumpDir[0] != 0) {
        dump(name, x, y, w, h, depth, clutX, clutY);
    }
    e->tex = packDir[0] != 0 ? load(name, w * (depth == 0 ? 4 : depth == 1 ? 2 : 1), h) : 0;
    return e->tex;
}
