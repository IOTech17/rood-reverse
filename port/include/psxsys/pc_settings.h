/* The player's settings (port/src/settings.c) and the setup window that
 * edits them (port/editor/setup.cpp). Plain C types only: the setup window
 * is C++, outside the game's 32-bit `long` world. */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

enum { PC_RENDER_SOFTWARE, PC_RENDER_OPENGL, PC_RENDER_VULKAN };

typedef struct PcSettings {
    char disc[1024];        /* the player's disc image */
    char mod[1024];         /* --mod folder, "" none */
    char texturePack[1024]; /* --texture-pack folder, "" none */
    int renderer;           /* PC_RENDER_* */
    int scale;              /* 1-8 */
    int antialias;          /* 0, 2, 4, 8 */
    int textureFilter;      /* 0 off, 1 bilinear, 2 trilinear */
    int anisotropy;         /* 0, 2, 4, 8, 16: with a texture filter */
    int steadyTextures;
    int inBetween;
    int smoothText;
    int ps1Colours;
    int dither;
    int aspectW, aspectH;
    int hud43;
    int fullscreen;
    int fastLoading;
    int sticks;      /* PC_STICKS_* of pc_pad.h */
    int deadZone;    /* of the sticks, percent */
    int cameraSpeed; /* percent */
    int invertX, invertY;
} PcSettings;

/* The look the game has without any option. */
void pc_settings_default(PcSettings* s);

/* One setting by its name in the file ("texture_filter", "bilinear"). 0 if the
 * name or the value is not valid (s is then unchanged). */
int pc_settings_set(PcSettings* s, const char* key, const char* value);

/* $XDG_CONFIG_HOME/vagrantstory/<name> (default ~/.config); NULL without a
 * home folder. The result is overwritten by the next call. */
const char* pc_config_path(const char* name);

/* settings.ini over the defaults. 0 if there is no file. */
int pc_settings_load(PcSettings* s);
/* Written to a new file, then renamed over the old one. 0 on failure. */
int pc_settings_save(const PcSettings* s);

/* What a path chosen as the player's game files is (port/src/disc_check.c). */
enum {
    PC_DISC_BAD,    /* unusable: message says why */
    PC_DISC_UNSURE, /* starts, but is not the verified game: message says why */
    PC_DISC_GOOD,
};

/* path: a raw image (.bin/.img), its .cue, or a folder holding one. Fills
 * image (the raw image's path) and message (plain words). Only reads. */
int pc_disc_check(const char* path, char* image, int imageSize, char* message, int messageSize);
/* Reads the whole image: 1 the copy the port was tested with, 0 another or
 * damaged one, -1 unreadable. *percent goes 0-100; *stop ends it early (-1).
 * Can run in a thread. */
int pc_disc_verify(const char* image, volatile int* percent, volatile int* stop);

/* What the setup window needs from the executable. */
typedef struct PcSetupHost {
    int (*set)(PcSettings* s, const char* key, const char* value);
    int (*save)(const PcSettings* s);
    int (*disc_check)(const char* path, char* image, int imageSize, char* message, int messageSize);
    int (*disc_verify)(const char* image, volatile int* percent, volatile int* stop);
    const char* settingsPath;
    const char* savesPath; /* the memory card's file */
    const char* notice;    /* why the window opened, or NULL */
} PcSetupHost;

/* Runs the setup window: 1 = start the game (settings saved), 0 = closed,
 * -1 = no window could be opened. */
__attribute__((visibility("default"))) int pc_setup_run(PcSettings* s, const PcSetupHost* host);

#ifdef __cplusplus
}
#endif
