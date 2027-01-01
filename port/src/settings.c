/* The player's settings file (pc_settings.h): "name = value" lines, written
 * by the setup window and readable by hand. Command-line options are applied
 * after it, so they win. */
#include "pc_pad.h"
#include "pc_platform.h"
#include "pc_settings.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char* const rendererNames[] = { "software", "opengl", "vulkan" };
static const char* const filterNames[] = { "off", "bilinear", "trilinear" };
static const char* const stickNames[] = { "off", "ps1", "camera" };

/* "key_<name>" and "pad_<name>" in the file. SDL names a controller's buttons
 * by position: south = Cross, east = Circle, ... */
static const struct {
    const char* name;
    int key, pad;
} buttons[PC_BUTTONS] = {
    { "l2", SDL_SCANCODE_1, PC_PAD_TRIGGER + SDL_GAMEPAD_AXIS_LEFT_TRIGGER },
    { "r2", SDL_SCANCODE_3, PC_PAD_TRIGGER + SDL_GAMEPAD_AXIS_RIGHT_TRIGGER },
    { "l1", SDL_SCANCODE_Q, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER },
    { "r1", SDL_SCANCODE_E, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER },
    { "triangle", SDL_SCANCODE_D, SDL_GAMEPAD_BUTTON_NORTH },
    { "circle", SDL_SCANCODE_C, SDL_GAMEPAD_BUTTON_EAST },
    { "cross", SDL_SCANCODE_X, SDL_GAMEPAD_BUTTON_SOUTH },
    { "square", SDL_SCANCODE_S, SDL_GAMEPAD_BUTTON_WEST },
    { "select", SDL_SCANCODE_BACKSPACE, SDL_GAMEPAD_BUTTON_BACK },
    { "l3", PC_UNBOUND, SDL_GAMEPAD_BUTTON_LEFT_STICK },
    { "r3", PC_UNBOUND, SDL_GAMEPAD_BUTTON_RIGHT_STICK },
    { "start", SDL_SCANCODE_RETURN, SDL_GAMEPAD_BUTTON_START },
    { "up", SDL_SCANCODE_UP, SDL_GAMEPAD_BUTTON_DPAD_UP },
    { "right", SDL_SCANCODE_RIGHT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT },
    { "down", SDL_SCANCODE_DOWN, SDL_GAMEPAD_BUTTON_DPAD_DOWN },
    { "left", SDL_SCANCODE_LEFT, SDL_GAMEPAD_BUTTON_DPAD_LEFT },
};

int pc_settings_key_free(int k)
{
    return k != SDL_SCANCODE_ESCAPE && k != SDL_SCANCODE_F1 && k != SDL_SCANCODE_F2 && k != SDL_SCANCODE_F3
        && k != SDL_SCANCODE_F5 && k != SDL_SCANCODE_F9 && k != SDL_SCANCODE_F11
        && (int)SDL_GetScancodeFromName(SDL_GetScancodeName((SDL_Scancode)k)) == k;
}

/* "key_cross", "X" or "pad_l2", "lefttrigger", with SDL's names; "none". */
static int set_button(PcSettings* s, const char* key, const char* v)
{
    int pad = strncmp(key, "pad_", 4) == 0, n, code;
    for (n = 0; n < PC_BUTTONS && strcmp(key + 4, buttons[n].name) != 0; ++n) {
    }
    if (n == PC_BUTTONS) {
        return 0;
    }
    if (strcmp(v, "none") == 0) {
        code = PC_UNBOUND;
    } else if (!pad) {
        code = SDL_GetScancodeFromName(v);
        if (code == SDL_SCANCODE_UNKNOWN || !pc_settings_key_free(code)) {
            return 0;
        }
    } else if (strcmp(v, "lefttrigger") == 0 || strcmp(v, "righttrigger") == 0) {
        code = PC_PAD_TRIGGER + SDL_GetGamepadAxisFromString(v);
    } else {
        code = SDL_GetGamepadButtonFromString(v);
        if (code == SDL_GAMEPAD_BUTTON_INVALID) {
            return 0;
        }
    }
    (pad ? s->pads : s->keys)[n] = code;
    return 1;
}

static const char* button_value(int pad, int code)
{
    return code == PC_UNBOUND ? "none"
        : !pad                ? SDL_GetScancodeName((SDL_Scancode)code)
        : code >= PC_PAD_TRIGGER
        ? SDL_GetGamepadStringForAxis((SDL_GamepadAxis)(code - PC_PAD_TRIGGER))
        : SDL_GetGamepadStringForButton((SDL_GamepadButton)code);
}

void pc_settings_default(PcSettings* s)
{
    int i;
    memset(s, 0, sizeof *s);
    for (i = 0; i < PC_BUTTONS; ++i) {
        s->keys[i] = buttons[i].key;
        s->pads[i] = buttons[i].pad;
    }
    s->scale = 1;
    s->aspectW = 4;
    s->aspectH = 3;
    s->deadZone = PC_DEAD_ZONE_PS1;
    s->cameraSpeed = 100;
}

static int set_flag(int* out, const char* v)
{
    int on = strcmp(v, "on") == 0;
    if (!on && strcmp(v, "off") != 0) {
        return 0;
    }
    *out = on;
    return 1;
}

static int set_path(char* out, size_t size, const char* v)
{
    if (strlen(v) >= size || strchr(v, '\n') != NULL) {
        return 0;
    }
    strcpy(out, v);
    return 1;
}

static int set_number(int* out, const char* v, int low, int high)
{
    char* end;
    long n = strtol(v, &end, 10);
    if (end == v || *end != '\0' || n < low || n > high) {
        return 0;
    }
    *out = (int)n;
    return 1;
}

int pc_settings_set(PcSettings* s, const char* key, const char* v)
{
    int n, w, h;
    char rest;
    if (strcmp(key, "disc") == 0) {
        return set_path(s->disc, sizeof s->disc, v);
    }
    if (strcmp(key, "mod") == 0) {
        return set_path(s->mod, sizeof s->mod, v);
    }
    if (strcmp(key, "texture_pack") == 0) {
        return set_path(s->texturePack, sizeof s->texturePack, v);
    }
    if (strcmp(key, "renderer") == 0) {
        for (n = 0; n < 3; ++n) {
            if (strcmp(v, rendererNames[n]) == 0) {
                s->renderer = n;
                return 1;
            }
        }
        return 0;
    }
    if (strcmp(key, "scale") == 0) {
        return set_number(&s->scale, v, 1, 8);
    }
    if (strcmp(key, "antialias") == 0) {
        if (!set_number(&n, v, 0, 8) || (n != 0 && n != 2 && n != 4 && n != 8)) {
            return 0;
        }
        s->antialias = n;
        return 1;
    }
    if (strcmp(key, "texture_filter") == 0) {
        if (strcmp(v, "on") == 0) { /* files from before the types */
            v = "bilinear";
        }
        for (n = 0; n < 3; ++n) {
            if (strcmp(v, filterNames[n]) == 0) {
                s->textureFilter = n;
                return 1;
            }
        }
        return 0;
    }
    if (strcmp(key, "anisotropy") == 0) {
        if (!set_number(&n, v, 0, 16) || (n != 0 && n != 2 && n != 4 && n != 8 && n != 16)) {
            return 0;
        }
        s->anisotropy = n;
        return 1;
    }
    if (strcmp(key, "steady_textures") == 0) {
        return set_flag(&s->steadyTextures, v);
    }
    if (strcmp(key, "in_between") == 0) {
        return set_flag(&s->inBetween, v);
    }
    if (strcmp(key, "smooth_text") == 0) {
        return set_flag(&s->smoothText, v);
    }
    if (strcmp(key, "clean_movies") == 0) {
        return set_flag(&s->cleanMovies, v);
    }
    if (strcmp(key, "ps1_colours") == 0) {
        return set_flag(&s->ps1Colours, v);
    }
    if (strcmp(key, "dither") == 0) {
        return set_flag(&s->dither, v);
    }
    if (strcmp(key, "hud_4_3") == 0) {
        return set_flag(&s->hud43, v);
    }
    if (strcmp(key, "fullscreen") == 0) {
        return set_flag(&s->fullscreen, v);
    }
    if (strcmp(key, "fast_loading") == 0) {
        return set_flag(&s->fastLoading, v);
    }
    if (strncmp(key, "key_", 4) == 0 || strncmp(key, "pad_", 4) == 0) {
        return set_button(s, key, v);
    }
    if (strcmp(key, "sticks") == 0) {
        for (n = 0; n < 3; ++n) {
            if (strcmp(v, stickNames[n]) == 0) {
                s->sticks = n;
                return 1;
            }
        }
        return 0;
    }
    if (strcmp(key, "stick_dead_zone") == 0) {
        return set_number(&s->deadZone, v, 5, 80);
    }
    if (strcmp(key, "camera_speed") == 0) {
        return set_number(&s->cameraSpeed, v, 25, 300);
    }
    if (strcmp(key, "invert_camera_x") == 0) {
        return set_flag(&s->invertX, v);
    }
    if (strcmp(key, "invert_camera_y") == 0) {
        return set_flag(&s->invertY, v);
    }
    if (strcmp(key, "aspect") == 0) { /* the range of --aspect */
        if (sscanf(v, "%4d:%4d%c", &w, &h, &rest) != 2 || w <= 0 || h <= 0 || w * 3 < h * 4 || w > h * 4) {
            return 0;
        }
        s->aspectW = w;
        s->aspectH = h;
        return 1;
    }
    return 0;
}

const char* pc_config_path(const char* name)
{
    static PC_HOST char path[1024];
    const char* config = getenv("XDG_CONFIG_HOME");
    const char* home = getenv("HOME");
    if (config != NULL && *config == '/') {
        snprintf(path, sizeof path, "%s/vagrantstory/%s", config, name);
    } else if (home != NULL && *home != '\0') {
        snprintf(path, sizeof path, "%s/.config/vagrantstory/%s", home, name);
    } else {
        return NULL;
    }
    return path;
}

int pc_settings_load(PcSettings* s)
{
    char line[1200];
    const char* path = pc_config_path("settings.ini");
    FILE* f = path != NULL ? fopen(path, "r") : NULL;
    pc_settings_default(s);
    if (f == NULL) {
        return 0;
    }
    while (fgets(line, sizeof line, f) != NULL) {
        char* eq = strchr(line, '=');
        char* end;
        line[strcspn(line, "\r\n")] = '\0';
        if (line[0] == '#' || line[0] == '\0') {
            continue;
        }
        if (eq == NULL) {
            pc_log("settings: line not understood: %s", line);
            continue;
        }
        for (end = eq; end > line && end[-1] == ' '; --end) {
        }
        *end = '\0';
        for (++eq; *eq == ' '; ++eq) {
        }
        if (!pc_settings_set(s, line, eq)) {
            pc_log("settings: %s = %s is not valid, ignored", line, eq);
        }
    }
    fclose(f);
    return 1;
}

int pc_settings_save(const PcSettings* s)
{
    char temp[1040];
    const char* path = pc_config_path("settings.ini");
    FILE* f;
    int ok, i;
    if (path == NULL) {
        return 0;
    }
    pc_make_parent_dirs(path);
    snprintf(temp, sizeof temp, "%s.new", path);
    f = fopen(temp, "w");
    if (f == NULL) {
        return 0;
    }
#define FLAG(v) ((v) ? "on" : "off")
    fprintf(f, "# Vagrant Story PC port. Change these with the setup window (--setup) or by hand.\n"
        "disc = %s\nrenderer = %s\nscale = %d\nantialias = %d\ntexture_filter = %s\nanisotropy = %d\n"
        "steady_textures = %s\nin_between = %s\nsmooth_text = %s\nclean_movies = %s\nps1_colours = %s\n"
        "dither = %s\naspect = %d:%d\nhud_4_3 = %s\nfullscreen = %s\nfast_loading = %s\n"
        "sticks = %s\nstick_dead_zone = %d\ncamera_speed = %d\ninvert_camera_x = %s\ninvert_camera_y = %s\n"
        "texture_pack = %s\nmod = %s\n",
        s->disc, rendererNames[s->renderer], s->scale, s->antialias, filterNames[s->textureFilter], s->anisotropy,
        FLAG(s->steadyTextures), FLAG(s->inBetween), FLAG(s->smoothText), FLAG(s->cleanMovies), FLAG(s->ps1Colours), FLAG(s->dither), s->aspectW, s->aspectH, FLAG(s->hud43), FLAG(s->fullscreen), FLAG(s->fastLoading),
        stickNames[s->sticks], s->deadZone, s->cameraSpeed, FLAG(s->invertX), FLAG(s->invertY), s->texturePack, s->mod);
    for (i = 0; i < PC_BUTTONS; ++i) {
        fprintf(f, "key_%s = %s\npad_%s = %s\n", buttons[i].name, button_value(0, s->keys[i]), buttons[i].name,
            button_value(1, s->pads[i]));
    }
    ok = !ferror(f);
    ok = fclose(f) == 0 && ok && rename(temp, path) == 0;
    if (!ok) {
        remove(temp);
    }
    return ok;
}
