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

/* The textures seen: key -> GL texture (0: none in the pack) and, for an
 * image painted for another palette, that palette's texture. */
#define SLOTS 16384
typedef struct {
    uint64_t key;
    unsigned tex, pal;
    int used;
} Slot;
static PC_HOST Slot* slots;
static PC_HOST int slotCount, fullWarned;

/* The pack's "-all" images: one image for every palette of a texture. */
#define ALLS 4096
typedef struct {
    uint64_t hash, clut;
    int depth, loaded;
    unsigned tex, pal;
} AllImage;
static PC_HOST AllImage* alls;
static PC_HOST int allCount;

static SDL_EnumerationResult SDLCALL index_pack(void* user, const char* dir, const char* name)
{
    unsigned long long hash, clut;
    int bits, end = 0;
    (void)user;
    (void)dir;
    if (SDL_sscanf(name, "%16llx-%16llx-%d-all.png%n", &hash, &clut, &bits, &end) == 3 && end > 0
        && name[end] == 0 && (bits == 4 || bits == 8) && allCount < ALLS) {
        AllImage* a = &alls[allCount++];
        a->hash = hash;
        a->clut = clut;
        a->depth = bits == 4 ? 0 : 1;
    }
    return SDL_ENUM_CONTINUE;
}

void pc_texpack_dirs(const char* dump, const char* pack)
{
    if (dump != NULL) {
        SDL_strlcpy(dumpDir, dump, sizeof dumpDir);
        SDL_CreateDirectory(dumpDir);
    }
    if (pack != NULL) {
        SDL_strlcpy(packDir, pack, sizeof packDir);
        if (alls == NULL) {
            alls = calloc(ALLS, sizeof *alls);
        }
        if (alls != NULL) {
            SDL_EnumerateDirectory(packDir, index_pack, NULL);
            pc_log("texpack: %s: %d images for every palette", packDir, allCount);
        }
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

void pc_texpack_name(char* out, int size, uint64_t hash, int depth, int clutX, int clutY)
{
    make_name(out, size, hash, clut_hash(depth, clutX, clutY), depth);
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

static void save_png(const char* path, uint8_t* rgba, int w, int h)
{
    SDL_Surface* s = SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_RGBA32, rgba, w * 4);
    if (s != NULL) {
        if (!SDL_SavePNG(s, path)) {
            pc_log("texpack: cannot write %s: %s", path, SDL_GetError());
        }
        SDL_DestroySurface(s);
    }
}

/* The texture, and for 4 and 8-bit ones their palette as
 * palettes/<clut hash>.png (16 or 256 x 1), for "-all" images. */
static void dump(const char* name, uint64_t clut, int x, int y, int w, int h, int depth, int clutX, int clutY)
{
    char path[700];
    int tw;
    uint8_t* rgba;
    SDL_snprintf(path, sizeof path, "%s/%s.png", dumpDir, name);
    if (!SDL_GetPathInfo(path, NULL)) { /* else dumped by an earlier run */
        rgba = decode(x, y, w, h, depth, clutX, clutY, &tw);
        if (rgba != NULL) {
            save_png(path, rgba, tw, h);
            free(rgba);
        }
    }
    if (depth == 2) {
        return;
    }
    SDL_snprintf(path, sizeof path, "%s/palettes", dumpDir);
    SDL_CreateDirectory(path);
    SDL_snprintf(path, sizeof path, "%s/palettes/%016llx.png", dumpDir, (unsigned long long)clut);
    if (!SDL_GetPathInfo(path, NULL)) {
        rgba = decode(clutX, clutY, depth == 0 ? 16 : 256, 1, 2, 0, 0, &tw);
        if (rgba != NULL) {
            save_png(path, rgba, tw, 1);
            free(rgba);
        }
    }
}

/* An image at the upload's own size (tw x h texels) is drawn sharp, as the
 * game; a larger one is filtered. tw 0: a palette (read texel by texel). */
static unsigned load(const char* name, int tw, int h)
{
    char path[700];
    SDL_Surface *s, *rgba;
    GLuint tex = 0;
    SDL_snprintf(path, sizeof path, "%s/%s.png", packDir, name);
    if (!SDL_GetPathInfo(path, NULL)) {
        if (tw != 0) {
            return 0;
        }
        pc_log("texpack: %s is missing", path);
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
    int sharp = tw == 0 || (rgba->w == tw && rgba->h == h);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, sharp ? GL_NEAREST : GL_LINEAR_MIPMAP_LINEAR);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, sharp ? GL_NEAREST : GL_LINEAR);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl_TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl_PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    gl_PixelStorei(GL_UNPACK_ROW_LENGTH, rgba->pitch / 4);
    gl_TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, rgba->w, rgba->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba->pixels);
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
    pc_log("texpack: loaded %s.png (%dx%d)", name, rgba->w, rgba->h);
    SDL_DestroySurface(rgba);
    return tex;
}

/* The pack's image for every palette of this texture, loaded on first use. */
static AllImage* find_all(uint64_t hash, int depth, int tw, int h)
{
    for (int i = 0; i < allCount; ++i) {
        AllImage* a = &alls[i];
        char name[80];
        if (a->hash != hash || a->depth != depth) {
            continue;
        }
        if (!a->loaded) {
            a->loaded = 1;
            make_name(name, sizeof name, a->hash, a->clut, a->depth);
            SDL_strlcat(name, "-all", sizeof name);
            a->tex = load(name, tw, h);
            SDL_snprintf(name, sizeof name, "palettes/%016llx", (unsigned long long)a->clut);
            a->pal = a->tex != 0 ? load(name, 0, 0) : 0; /* 0, 0: always sharp */
            if (a->pal == 0) {
                a->tex = 0;
            }
        }
        return a->tex != 0 ? a : NULL;
    }
    return NULL;
}

unsigned pc_texpack_find(int x, int y, int w, int h, uint64_t hash, int depth, int clutX, int clutY,
    unsigned* palette)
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
        *palette = e->pal;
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
        dump(name, clut, x, y, w, h, depth, clutX, clutY);
    }
    e->tex = 0;
    e->pal = 0;
    if (packDir[0] != 0) {
        int tw = w * (depth == 0 ? 4 : depth == 1 ? 2 : 1);
        e->tex = load(name, tw, h);
        if (e->tex == 0 && depth != 2) {
            AllImage* a = find_all(hash, depth, tw, h);
            if (a != NULL) {
                e->tex = a->tex;
                e->pal = a->pal;
            }
        }
    }
    *palette = e->pal;
    return e->tex;
}
