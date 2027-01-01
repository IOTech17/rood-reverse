/* Game window and input (SDL3).
 *
 * Shows the PS1 display area produced by the software GPU, scaled to the
 * window with a 4:3 picture (the PS1 output is 4:3 whatever its horizontal
 * resolution). This is the simple presentation path; --gl and --vulkan draw
 * with the hardware renderer instead (gpu_gl.c, gpu_vk.c).
 *
 * Input: keyboard and any SDL gamepad, merged into one PS1 digital pad.
 *   Keyboard: arrows = D-pad, X = Cross, C = Circle, S = Square,
 *   D = Triangle, Q = L1, E = R1, 1 = L2, 3 = R2, Enter = Start,
 *   Backspace = Select. F11 toggles full screen. Closing the window quits
 *   (Escape is deliberately not bound to quit: players press it to cancel).
 */
#include "pc_window.h"
#include "pc_clock.h"
#include "pc_editor.h"
#include "pc_gl.h"
#include "pc_mods.h"
#include "pc_movie.h"
#include "pc_gpu.h"
#include "pc_gpu_backend.h"
#include "pc_gpu_gl.h"
#include "pc_gpu_vk.h"
#include "pc_gte.h"
#include "pc_hud.h"
#include "pc_iso9660.h"
#include "pc_pad.h"
#include "pc_platform.h"
#include "pc_timing.h"
#include "pc_times.h"
#include "pc_present_gl.h"
#include "pc_settings.h"
#include "pc_state.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WINDOW_SCALE   3   /* initial size: 320x240 * 3 (wider with --aspect) */
#define WINDOW_H       (240 * WINDOW_SCALE)
#define WINDOW_W       ((WINDOW_H * pc_aspect_w + pc_aspect_h / 2) / pc_aspect_h)

static PC_HOST SDL_Window* window;
static PC_HOST SDL_Renderer* renderer;
static PC_HOST SDL_Texture* texture;
static PC_HOST int texW, texH;
static PC_HOST int textureSmooth, movieShown; /* show_picture, show_movie */
/* Sharp-bilinear scaling: the game picture is first enlarged by a whole
 * factor with nearest-neighbour (every PS1 pixel the same size, edges
 * crisp), then only the remaining fractional step to the window size is
 * smoothed. Plain nearest-neighbour at a non-whole factor makes some pixels
 * one screen pixel wider than others, which looks like wobbling lines. */
static PC_HOST SDL_Texture* upscaled;
static PC_HOST int upW, upH;
#define MAX_UPSCALED 4096 /* cap on the intermediate texture's width */
static void draw_sharp(SDL_Texture* picture);
/* Live view of the paused editor: the trial run ends when the game has shown
 * its other buffer twice (the first may have been drawn before the change),
 * or after PREVIEW_MAX frames (screens drawn once). */
#define PREVIEW_MAX 12
static PC_HOST int previewFrames, previewFlips, previewY;
static PC_HOST uint8_t* rgb; /* display snapshot, heap (see the 24-bit window check) */
static PC_HOST uint16_t keyboardButtons;
static PC_HOST SDL_Gamepad* gamepads[4];
static PC_HOST int editorAtStart;
/* --gl: an OpenGL 3.3 window (present_gl.c) instead of SDL's renderer. */
static PC_HOST int useGl;    /* 1 the GL renderer draws, 2 the software picture in a GL window */
/* --vulkan: SDL's own Vulkan renderer shows the picture gpu_vk.c drew. */
static PC_HOST int useVulkan;
static PC_HOST SDL_Texture* vkPicture; /* this frame's, or NULL: the software picture */
static PC_HOST int glScale = 1, glExact;
static PC_HOST SDL_GLContext glContext;

/* Added to every window's flags: full screen, or hidden (pc_window_probe). */
static PC_HOST SDL_WindowFlags windowFlags = SDL_WINDOW_RESIZABLE;

void pc_window_open_editor_at_start(void) { editorAtStart = 1; }
void pc_window_fullscreen(int on) { windowFlags = SDL_WINDOW_RESIZABLE | (on ? SDL_WINDOW_FULLSCREEN : 0); }
void pc_window_use_gl(int renderer, int scale, int exact)
{
    useVulkan = renderer == 2;
    useGl = useVulkan ? 0 : renderer ? 1 : 2;
    glScale = scale;
    glExact = exact;
}

/* --window-shot: the whole window (editor included) saved at one frame. */
static PC_HOST long shotFrame = -1;
static PC_HOST const char* shotPath;

void pc_window_shot_at(long frame, const char* path)
{
    shotFrame = frame;
    shotPath = path;
}

/* The editor's pixel pick (pc_gpu.h): heap, outside save states. */
static void pick_enable(int on)
{
    if (on && pc_gpu_pick == NULL) {
        pc_gpu_pick = calloc((size_t)PC_VRAM_W * PC_VRAM_H, sizeof *pc_gpu_pick);
    } else if (!on && pc_gpu_pick != NULL) {
        free(pc_gpu_pick);
        pc_gpu_pick = NULL;
    }
}

static uintptr_t pick_at(int x, int y)
{
    if (pc_gpu_pick == NULL || x < 0 || y < 0 || x >= pc_display.w || y >= pc_display.h) {
        return 0;
    }
    return pc_gpu_pick[((pc_display.y + y) & (PC_VRAM_H - 1)) * PC_VRAM_W + ((pc_display.x + x) & (PC_VRAM_W - 1))];
}

static void wire_enable(int on) { pc_gpu_wire_on = on; }

static void write_ppm(const char* path, const uint8_t* rgb, int w, int h);

/* VS_WINDOW_SHOT_DELAY=N (QA): N window pictures later, for a paused editor. */
static int shot_due(void)
{
    static PC_HOST int delay = -1;
    if (delay < 0) {
        delay = SDL_getenv("VS_WINDOW_SHOT_DELAY") ? atoi(SDL_getenv("VS_WINDOW_SHOT_DELAY")) : 0;
    }
    return shotPath != NULL && pc_frames_shown() == shotFrame && delay-- <= 0;
}

/* The window's pixels as they are shown (8-bit RGB, malloc'd), NULL: not readable. */
static uint8_t* read_window(int* w, int* h)
{
    uint8_t* packed = NULL;
    if (glContext != NULL) {
        SDL_GetWindowSizeInPixels(window, w, h);
        packed = malloc((size_t)*w * (size_t)*h * 3);
        if (packed != NULL && !pc_present_gl_read(*w, *h, packed)) {
            free(packed);
            packed = NULL;
        }
    } else {
        SDL_Surface* s = SDL_RenderReadPixels(renderer, NULL);
        if (s != NULL && (packed = malloc((size_t)s->w * (size_t)s->h * 3)) != NULL) {
            SDL_ConvertPixels(s->w, s->h, s->format, s->pixels, s->pitch, SDL_PIXELFORMAT_RGB24, packed, s->w * 3);
            *w = s->w;
            *h = s->h;
        }
        SDL_DestroySurface(s);
    }
    return packed;
}

static void save_window_shot(void)
{
    int w = 0, h = 0;
    uint8_t* packed = read_window(&w, &h);
    if (packed != NULL) {
        write_ppm(shotPath, packed, w, h);
        pc_log("window: frame %ld saved to %s (%dx%d)", shotFrame, shotPath, w, h);
    } else {
        pc_log("window: cannot read the window for %s", shotPath);
    }
    free(packed);
}

/* VS_WINDOW_SEQ=FIRST-LAST:FILE (QA): every picture the window shows, as PPM
 * one after another, "# F real" or "# F mid" (an in-between one). */
static void dump_window(int between)
{
    static PC_HOST int opened;
    static PC_HOST int first, last;
    static PC_HOST FILE* out;
    if (!opened) {
        const char* e = SDL_getenv("VS_WINDOW_SEQ");
        opened = 1;
        if (e != NULL && SDL_strchr(e, ':') != NULL && SDL_sscanf(e, "%d-%d", &first, &last) == 2) {
            out = fopen(SDL_strchr(e, ':') + 1, "wb");
        }
    }
    if (out != NULL && pc_frames_shown() >= first && pc_frames_shown() <= last) {
        int w = 0, h = 0;
        uint8_t* packed = read_window(&w, &h);
        if (packed != NULL) {
            fprintf(out, "P6\n# %ld %s\n%d %d\n255\n", pc_frames_shown(), between ? "mid" : "real", w, h);
            fwrite(packed, 3, (size_t)w * (size_t)h, out);
            fflush(out);
        }
        free(packed);
    }
}

static PC_HOST int keys[PC_BUTTONS], pads[PC_BUTTONS]; /* PcSettings */

void pc_window_buttons(const int* newKeys, const int* newPads)
{
    memcpy(keys, newKeys, sizeof keys);
    memcpy(pads, newPads, sizeof pads);
}

/* For the editor: a whole file of the disc, in a malloc'd buffer. */
static uint32_t read_disc_file(const char* path, void** data)
{
    uint32_t lba, size;
    void* buf;
    *data = NULL;
    if (!pc_iso_find(path, &lba, &size) || size == 0 || size > (64u << 20)) {
        return 0;
    }
    buf = malloc(size);
    if (buf == NULL || !pc_iso_read(lba, size, 0, buf, size)) {
        free(buf);
        return 0;
    }
    *data = buf;
    return size;
}

static int startW, startH; /* the window's first size */

/* --gl: an OpenGL 3.3 core window; 0 (nothing left open) if unavailable. */
static int open_gl(void)
{
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    window = SDL_CreateWindow("Vagrant Story", startW, startH,
        windowFlags | SDL_WINDOW_OPENGL);
    if (window == NULL) {
        pc_log("window: no OpenGL window: %s", SDL_GetError());
        return 0;
    }
    glContext = SDL_GL_CreateContext(window);
    if (glContext == NULL || !SDL_GL_MakeCurrent(window, glContext) || !pc_present_gl_init()) {
        pc_log("window: no OpenGL 3.3 context: %s", SDL_GetError());
        if (glContext != NULL) {
            SDL_GL_DestroyContext(glContext);
            glContext = NULL;
        }
        SDL_DestroyWindow(window);
        window = NULL;
        return 0;
    }
    /* The game paces itself on the emulated vblank (timing.c). */
    SDL_GL_SetSwapInterval(0);
    if (useGl == 1 && !pc_gpu_gl_init(glScale, glExact)) {
        pc_log("window: the GL renderer failed, showing the software picture");
    }
    return 1;
}

/* --vulkan: SDL's renderer on Vulkan, and ours on its device; 0 (nothing
 * left open) if unavailable. */
static int open_vulkan(void)
{
    window = SDL_CreateWindow("Vagrant Story", startW, startH,
        windowFlags | SDL_WINDOW_VULKAN);
    renderer = window ? SDL_CreateRenderer(window, "vulkan") : NULL;
    if (renderer == NULL) {
        pc_log("window: no Vulkan window: %s", SDL_GetError());
        SDL_DestroyWindow(window);
        window = NULL;
        return 0;
    }
    pc_gpu_backend = &pc_gpu_backend_vk;
    if (!pc_gpu_vk_device(renderer) || !pc_gpu_gl_init(glScale, glExact)) {
        pc_log("window: the Vulkan renderer failed, showing the software picture");
    }
    return 1;
}

/* --probe (the setup window runs it in a process of its own): starts a
 * hardware renderer as the game would, in a hidden window, and prints
 * "probe: SAMPLES SCALE NAME", the most it can do. 0 if it does not work. */
int pc_window_probe(int renderer_)
{
    char name[256];
    int samples = 0, size = 0;
    int ok;
    pc_window_use_gl(renderer_, 1, 0);
    windowFlags = SDL_WINDOW_HIDDEN;
    ok = SDL_Init(SDL_INIT_VIDEO) && (useVulkan ? open_vulkan() : open_gl()) && pc_gpu_gl_on;
    if (ok && useVulkan) {
        pc_gpu_vk_limits(&samples, &size, name, sizeof name);
    } else if (ok) {
        gl_GetIntegerv(GL_MAX_SAMPLES, &samples);
        gl_GetIntegerv(GL_MAX_TEXTURE_SIZE, &size);
        SDL_snprintf(name, sizeof name, "%s", (const char*)gl_GetString(GL_RENDERER));
    }
    if (ok) {
        size /= PC_VRAM_W;
        printf("probe: %d %d %s\n", samples > 8 ? 8 : samples, size > 8 ? 8 : size, name);
        fflush(stdout);
    }
    return ok;
}

int pc_window_open(void)
{
    /* Keep the default Ctrl-C/SIGTERM behaviour: SDL's handlers would only
     * queue a quit event, which a hung game never reads. */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        pc_log("window: SDL_Init failed: %s", SDL_GetError());
        return 0;
    }
    startW = WINDOW_W;
    startH = WINDOW_H;
    if (SDL_getenv("VS_WINDOW_SIZE") != NULL) { /* WxH (QA) */
        SDL_sscanf(SDL_getenv("VS_WINDOW_SIZE"), "%dx%d", &startW, &startH);
    }
    if (useGl && !open_gl()) {
        pc_log("window: OpenGL unavailable, using SDL's renderer");
    }
    if (useVulkan && !open_vulkan()) {
        pc_log("window: Vulkan unavailable, using SDL's renderer");
    }
    if (glContext == NULL) {
        if (renderer == NULL
            && !SDL_CreateWindowAndRenderer("Vagrant Story", startW, startH, windowFlags, &window, &renderer)) {
            pc_log("window: cannot create the window: %s", SDL_GetError());
            SDL_Quit();
            return 0;
        }
        /* The game paces itself on the emulated vblank (timing.c), so the
         * renderer must not wait for the monitor as well. */
        SDL_SetRenderVSync(renderer, 0);
    }
    rgb = malloc(PC_VRAM_W * PC_VRAM_H * 3);
    if (rgb == NULL) {
        pc_fatal("window: out of memory");
    }
    pc_log("window: %s renderer", glContext ? "OpenGL 3.3" : SDL_GetRendererName(renderer));
    {
        PcEditorHost host = { &pc_vram[0][0], PC_VRAM_W, PC_VRAM_H, pc_frames_shown, read_disc_file,
            pc_state_request_save, pc_gte_ctrl, pick_enable, pick_at,
            glContext ? pc_present_gl_texture_rgba : NULL, pc_gpu_gl_on ? pc_gpu_gl_texture_name : NULL,
            pc_aspect_w, pc_aspect_h, wire_enable, pc_gpu_wire_edges, pc_disc_path, pc_mod_dir,
            pc_room_reload_request, pc_picture_shape };
        if (!pc_editor_init(window, renderer, &host)) {
            pc_log("window: the editor (F1) is not available");
        } else if (editorAtStart) {
            pc_editor_set_open(1);
        }
    }
    /* Every exit path (window closed, --max-frames) shuts SDL down cleanly. */
    atexit(pc_window_close);
    return 1;
}

static uint16_t gamepad_buttons(void)
{
    uint16_t pressed = 0;
    size_t i, b;
    for (i = 0; i < SDL_arraysize(gamepads); ++i) {
        if (gamepads[i] == NULL) {
            continue;
        }
        for (b = 0; b < PC_BUTTONS; ++b) {
            /* Triggers are analog on modern pads: treat half travel as pressed. */
            if (pads[b] == PC_UNBOUND                 ? 0
                    : pads[b] >= PC_PAD_TRIGGER
                    ? SDL_GetGamepadAxis(gamepads[i], (SDL_GamepadAxis)(pads[b] - PC_PAD_TRIGGER)) > 16384
                    : SDL_GetGamepadButton(gamepads[i], (SDL_GamepadButton)pads[b])) {
                pressed |= (uint16_t)(1u << b);
            }
        }
    }
    return pressed;
}

/* The sticks for pc_pad_set_sticks: of several controllers, the one that is
 * moved most. */
static void gamepad_sticks(void)
{
    static const SDL_GamepadAxis axes[4] = { SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY, SDL_GAMEPAD_AXIS_RIGHTX,
        SDL_GAMEPAD_AXIS_RIGHTY };
    int present = 0, most = -1, best[4] = { 0 };
    size_t i, a;
    for (i = 0; i < SDL_arraysize(gamepads); ++i) {
        int v[4], moved = 0;
        if (gamepads[i] == NULL || !SDL_GamepadHasAxis(gamepads[i], SDL_GAMEPAD_AXIS_LEFTX)
            || !SDL_GamepadHasAxis(gamepads[i], SDL_GAMEPAD_AXIS_RIGHTX)) {
            continue;
        }
        present = 1;
        for (a = 0; a < 4; ++a) {
            v[a] = SDL_GetGamepadAxis(gamepads[i], axes[a]);
            moved = SDL_max(moved, SDL_abs(v[a]));
        }
        if (moved > most) {
            most = moved;
            memcpy(best, v, sizeof best);
        }
    }
    pc_pad_set_sticks(present, best[0], best[1], best[2], best[3]);
}

static void add_gamepad(SDL_JoystickID id)
{
    size_t i;
    for (i = 0; i < SDL_arraysize(gamepads); ++i) {
        if (gamepads[i] == NULL) {
            gamepads[i] = SDL_OpenGamepad(id);
            if (gamepads[i] != NULL) {
                pc_log("input: gamepad '%s' connected", SDL_GetGamepadName(gamepads[i]));
            }
            return;
        }
    }
}

static void remove_gamepad(SDL_JoystickID id)
{
    size_t i;
    for (i = 0; i < SDL_arraysize(gamepads); ++i) {
        if (gamepads[i] != NULL && SDL_GetGamepadID(gamepads[i]) == id) {
            SDL_CloseGamepad(gamepads[i]);
            gamepads[i] = NULL;
        }
    }
}

static void handle_key(const SDL_KeyboardEvent* k)
{
    size_t i;
    if (k->down && !k->repeat) {
        if (k->scancode == SDL_SCANCODE_F11) {
            SDL_SetWindowFullscreen(window,
                (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) == 0);
            return;
        }
        /* Quick save state (F5) and load (F9), at the next frame boundary. */
        if ((k->scancode == SDL_SCANCODE_F5 || k->scancode == SDL_SCANCODE_F9)
            && pc_state_default_path() != NULL) {
            if (k->scancode == SDL_SCANCODE_F5) {
                pc_state_request_save(pc_state_default_path());
            } else {
                pc_state_request_load(pc_state_default_path());
            }
            return;
        }
    }
    for (i = 0; i < PC_BUTTONS; ++i) {
        if (keys[i] == (int)k->scancode) {
            if (k->down) {
                keyboardButtons |= (uint16_t)(1u << i);
            } else {
                keyboardButtons &= (uint16_t)~(1u << i);
            }
        }
    }
}

/* VS_TEST_PAD=FILE (QA): a simulated controller. Lines "FRAME NAME VALUE" in
 * order, NAME one of SDL's buttons (a, dpup...), axes (leftx... with -32768 to
 * 32767), "plug" (1 with sticks, 2 without, 0 out) or "key_" and a key. */
static void test_pad(void)
{
    static PC_HOST FILE* f;
    static PC_HOST int opened, value;
    static PC_HOST long at = -1;
    static PC_HOST char name[32];
    static PC_HOST SDL_JoystickID id;
    static PC_HOST SDL_Joystick* joystick;
    if (!opened) {
        const char* path = getenv("VS_TEST_PAD");
        opened = 1;
        f = path != NULL ? fopen(path, "r") : NULL;
    }
    while (f != NULL) {
        if (at < 0 && fscanf(f, "%ld %31s %d", &at, name, &value) != 3) {
            fclose(f);
            f = NULL;
            return;
        }
        if (at > pc_frames_shown()) {
            return;
        }
        if (strcmp(name, "plug") == 0) {
            if (joystick != NULL) {
                SDL_CloseJoystick(joystick);
                SDL_DetachVirtualJoystick(id);
                joystick = NULL;
            }
            if (value) {
                SDL_VirtualJoystickDesc d;
                SDL_INIT_INTERFACE(&d);
                d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
                d.name = "Test controller";
                d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
                d.naxes = value == 1 ? SDL_GAMEPAD_AXIS_COUNT : 0;
                d.button_mask = (1u << SDL_GAMEPAD_BUTTON_MISC1) - 1;
                d.axis_mask = value == 1 ? (1u << SDL_GAMEPAD_AXIS_COUNT) - 1 : 0;
                id = SDL_AttachVirtualJoystick(&d);
                joystick = SDL_OpenJoystick(id);
            }
        } else if (strncmp(name, "key_", 4) == 0) {
            SDL_Event e;
            SDL_zero(e);
            e.type = value ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
            e.key.scancode = SDL_GetScancodeFromName(name + 4);
            e.key.key = SDL_GetKeyFromScancode(e.key.scancode, SDL_KMOD_NONE, true);
            e.key.down = value != 0;
            e.key.windowID = SDL_GetWindowID(window);
            SDL_PushEvent(&e);
        } else if (SDL_GetGamepadAxisFromString(name) != SDL_GAMEPAD_AXIS_INVALID) {
            SDL_SetJoystickVirtualAxis(joystick, SDL_GetGamepadAxisFromString(name), (Sint16)value);
        } else {
            SDL_SetJoystickVirtualButton(joystick, SDL_GetGamepadButtonFromString(name), value != 0);
        }
        at = -1;
    }
}

void pc_window_poll_input(void)
{
    SDL_Event e;
    if (window == NULL) {
        return;
    }
    while (SDL_PollEvent(&e)) {
        if (pc_editor_event(&e)) {
            continue;
        }
        switch (e.type) {
        case SDL_EVENT_QUIT:
            pc_log("window: closed");
            exit(0);
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
            handle_key(&e.key);
            break;
        case SDL_EVENT_GAMEPAD_ADDED:
            add_gamepad(e.gdevice.which);
            break;
        case SDL_EVENT_GAMEPAD_REMOVED:
            remove_gamepad(e.gdevice.which);
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            keyboardButtons = 0; /* no stuck keys after alt-tab */
            break;
        default:
            break;
        }
    }
    test_pad();
    gamepad_sticks();
    pc_pad_set_buttons((uint16_t)(keyboardButtons | gamepad_buttons()));
}

/* --in-between: the picture to show halfway to the next one. */
static PC_HOST int betweenReady, betweenMissed, betweenLate, betweenRest;
static PC_HOST SDL_Texture* betweenPicture;

/* Shows the frame: the game picture alone, or the editor (F1) with the
 * picture in its Game panel. */
static void show_frame(int w, int h, int between)
{
    int editor = pc_editor_is_open();
    if (pc_state_trying) {
        return; /* the picture is ready: shown once the trial is undone */
    }
    if (glContext != NULL) {
        int winW = 0, winH = 0;
        SDL_GetWindowSizeInPixels(window, &winW, &winH);
        pc_present_gl_clear(winW, winH);
        if (editor) {
            pc_editor_render(pc_present_gl_game_texture(), w, h);
        } else {
            pc_present_gl_draw(winW, winH);
        }
        if (!between && shot_due()) {
            save_window_shot();
            shotPath = NULL;
        }
        dump_window(between);
        pc_gpu_gl_times();
        SDL_GL_SwapWindow(window);
        return;
    }
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);
    if (editor) {
        pc_editor_render((uintptr_t)(vkPicture ? vkPicture : texture), w, h);
    } else if (vkPicture != NULL || texture != NULL) {
        draw_sharp(vkPicture ? vkPicture : texture);
    }
    if (!between && shot_due()) {
        save_window_shot();
        shotPath = NULL;
    }
    dump_window(between);
    SDL_RenderPresent(renderer);
}

static void write_ppm(const char* path, const uint8_t* rgb, int w, int h)
{
    FILE* f = fopen(path, "wb");
    if (f != NULL) {
        fprintf(f, "P6\n%d %d\n255\n", w, h);
        fwrite(rgb, 3, (size_t)w * h, f);
        fclose(f);
    }
}

/* The hardware renderer's pixels (8-bit RGB). */
static int read_target(unsigned fbo, int x, int y, int w, int h, uint8_t* out)
{
    uint8_t* rgba;
    int done;
    if (glContext != NULL) {
        return pc_present_gl_read_fbo(fbo, x, y, w, h, out);
    }
    rgba = malloc((size_t)w * h * 4);
    done = rgba != NULL && pc_gpu_backend->read(x, y, w, h, rgba);
    for (size_t i = 0; done && i < (size_t)w * h; ++i) {
        SDL_memcpy(out + i * 3, rgba + i * 4, 3);
    }
    free(rgba);
    return done;
}

/* VS_GL_COMPARE=F1,F2,...:PREFIX (QA): at those frames, the software GPU's
 * picture (PREFIX-F-sw.ppm) and the GL renderer's (PREFIX-F-gl.ppm), the
 * same frame of the same run. */
static void compare_pictures(unsigned fbo, int x0, int y0, int s)
{
    static PC_HOST const char* frames; /* "F1,F2,...:PREFIX" or "rttN:PREFIX" */
    static PC_HOST const char* prefix;
    static PC_HOST int read;
    char path[512];
    int w = 0, h = 0, due = 0;
    long frame = pc_frames_shown();
    const char* f;
    uint8_t* gl;
    if (!read) {
        read = 1;
        frames = SDL_getenv("VS_GL_COMPARE");
        prefix = frames && SDL_strchr(frames, ':') ? SDL_strchr(frames, ':') + 1 : NULL;
    }
    if (prefix == NULL) {
        return;
    }
    if (SDL_strncmp(frames, "rtt", 3) == 0) {
        /* "rttN": frames from N that read drawn VRAM as a texture: at most
         * 12, 20 apart. */
        static PC_HOST long last = -100;
        static PC_HOST int count;
        due = pc_gpu_gl_rtt_frame == frame && frame >= atol(frames + 3) && frame - last >= 20 && count < 12;
        if (due) {
            last = frame;
            ++count;
        }
    }
    for (f = frames; f < prefix; f = SDL_strchr(f, ',') ? SDL_strchr(f, ',') + 1 : prefix) {
        due |= atol(f) == frame;
    }
    if (!due) {
        return;
    }
    if (!pc_gpu_snapshot(rgb, PC_VRAM_W * PC_VRAM_H * 3, &w, &h)) {
        return;
    }
    SDL_snprintf(path, sizeof path, "%s-%ld-sw.ppm", prefix, frame);
    write_ppm(path, rgb, w, h);
    gl = malloc((size_t)w * s * h * s * 3);
    if (gl != NULL && read_target(fbo, x0, y0, w * s, h * s, gl)) {
        SDL_snprintf(path, sizeof path, "%s-%ld-gl.ppm", prefix, frame);
        write_ppm(path, gl, w * s, h * s);
        pc_log("window: frame %ld compared pictures saved to %s-%ld-*.ppm", frame, prefix, frame);
    }
    free(gl);
}

/* A picture is shown: what is drawn from here on is the next one. */
static void begin_between(void)
{
    betweenMissed |= betweenReady;
    betweenReady = 0;
    pc_between_next();
    pc_gpu_gl_between_begin();
}

/* QA. VS_BETWEEN_SAME=1: everything drawn once more must give the same
 * picture. VS_BETWEEN_DUMP=FIRST-LAST:FILE: PPM pictures one after another,
 * "# F next" the next picture, "# F mid" the one before it, if there is one. */
static void between_test(int x, int y, int w, int h)
{
    static PC_HOST int same = -1;
    static PC_HOST long first = -1, last;
    static PC_HOST FILE* out;
    unsigned fbo;
    int s, drew;
    uint8_t *a, *b;
    if (same < 0) {
        const char* e = SDL_getenv("VS_BETWEEN_DUMP");
        same = SDL_getenv("VS_BETWEEN_SAME") != NULL;
        if (e != NULL && SDL_strchr(e, ':') != NULL && SDL_sscanf(e, "%ld-%ld", &first, &last) == 2) {
            out = fopen(SDL_strchr(e, ':') + 1, "wb");
        }
    }
    int dump = out != NULL && pc_frames_shown() >= first && pc_frames_shown() <= last;
    if (!same && !dump) {
        return;
    }
    pc_gpu_gl_finish(&fbo, &s);
    size_t size = (size_t)(w * s) * (size_t)(h * s) * 3;
    a = malloc(size);
    b = malloc(size);
    read_target(fbo, x * s, y * s, w * s, h * s, a);
    for (int whole = same; whole >= 0; --whole) {
        drew = pc_gpu_gl_between(x, y, w, h, whole);
        if (drew) {
            pc_gpu_gl_finish(&fbo, &s);
            read_target(fbo, x * s, y * s, w * s, h * s, b);
            pc_gpu_gl_between_end();
        }
        if (whole) {
            int x0 = 1 << 20, y0 = x0, x1 = -1, y1 = -1, n = 0;
            for (size_t i = 0; drew && i < size; ++i) {
                if (a[i] != b[i]) {
                    int px = (int)(i / 3) % (w * s) / s, py = (int)(i / 3) / (w * s) / s;
                    x0 = px < x0 ? px : x0;
                    x1 = px > x1 ? px : x1;
                    y0 = py < y0 ? py : y0;
                    y1 = py > y1 ? py : y1;
                    ++n;
                }
            }
            pc_log("between: %ld again: %s %d in %d,%d-%d,%d", pc_frames_shown(), !drew ? "not possible" : n != 0 ? "differs" : "same",
                n, x0, y0, x1, y1);
        } else if (dump) {
            fprintf(out, "P6\n# %ld next\n%d %d\n255\n", pc_frames_shown(), w * s, h * s);
            fwrite(a, 1, size, out);
            if (drew && pc_between_follows()) {
                fprintf(out, "P6\n# %ld mid\n%d %d\n255\n", pc_frames_shown(), w * s, h * s);
                fwrite(b, 1, size, out);
            }
            fflush(out);
        }
    }
    free(a);
    free(b);
}

/* The next picture is in the other buffer already: the one between it and
 * the one just shown. */
void pc_picture_drawn(void)
{
    static PC_HOST int lastX, lastY, otherX, otherY, lastW, lastH, restNext = 120, good;
    static PC_HOST long lastBlank;
    /* At 60 a second already (title, loading): no gap to fill. */
    int gap = pc_timing_blanks() - lastBlank > 1;
    int s;
    unsigned fbo;
    if (!pc_between_on || pc_state_trying || window == NULL || !pc_gpu_gl_on || !pc_display.enabled || pc_display.rgb24) {
        return;
    }
    if (pc_display.x != lastX || pc_display.y != lastY) {
        otherX = lastX;
        otherY = lastY;
        lastX = pc_display.x;
        lastY = pc_display.y;
    }
    /* Not shown in time: the computer is too slow for it. A rest of 4 s, then
     * twice as long each time, up to a minute. */
    lastBlank = pc_timing_blanks();
    if (betweenMissed && gap) {
        betweenLate += 8;
        good = 0;
    } else if (betweenLate > 0) {
        --betweenLate;
    }
    if (gap && betweenRest == 0 && ++good > 90) { /* 3 s without one */
        restNext = 120;
    }
    if (betweenLate > 64) {
        betweenLate = 0;
        betweenRest = restNext;
        restNext = restNext < 1800 ? restNext * 2 : restNext;
        pc_log("in-between pictures: too slow here, 30 a second for a while");
    }
    betweenReady = betweenMissed = 0;
    if (betweenRest > 0) {
        --betweenRest;
    } else if (gap && pc_display.w == lastW && pc_display.h == lastH && (otherX != lastX || otherY != lastY)) {
        between_test(otherX, otherY, lastW, lastH);
        if (pc_between_follows() && pc_gpu_gl_between(otherX, otherY, lastW, lastH, 0)) {
            pc_gpu_gl_finish(&fbo, &s);
            if (glContext != NULL) {
                pc_present_gl_which(1);
                pc_present_gl_from_fbo(fbo, otherX * s, otherY * s, lastW * s, lastH * s);
                pc_present_gl_which(0);
                betweenReady = 1;
            } else {
                int outW = 0, outH = 0;
                SDL_GetWindowSizeInPixels(window, &outW, &outH);
                betweenPicture = pc_gpu_vk_picture(otherX * s, otherY * s, lastW * s, lastH * s, outW, outH, 1);
                betweenReady = betweenPicture != NULL;
            }
            pc_gpu_gl_between_end();
        }
    }
    lastW = pc_display.w;
    lastH = pc_display.h;
}

void pc_window_between(void)
{
    SDL_Texture* real = vkPicture;
    if (!betweenReady || window == NULL) {
        return;
    }
    betweenReady = 0;
    if (pc_gpu_gl_between_late()) {
        return;
    }
    if (glContext != NULL) {
        pc_present_gl_which(1);
    } else {
        vkPicture = betweenPicture;
    }
    pc_times_between(pc_frames_shown());
    show_frame(texW, texH, 1);
    pc_present_gl_which(0);
    vkPicture = real;
}

/* An RGB picture as the next one shown. */
static int show_picture(const uint8_t* picture, int w, int h, int smooth)
{
    if (glContext != NULL) {
        pc_present_gl_upload(picture, w, h, smooth);
        return 1;
    }
    vkPicture = NULL;
    if (texture == NULL || w != texture->w || h != texture->h) {
        SDL_DestroyTexture(texture);
        texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGB24, SDL_TEXTUREACCESS_STREAMING, w, h);
        if (texture == NULL) {
            pc_log("window: cannot create a %dx%d texture: %s", w, h, SDL_GetError());
            return 0;
        }
    }
    SDL_SetTextureScaleMode(texture, smooth ? SDL_SCALEMODE_LINEAR : SDL_SCALEMODE_NEAREST);
    textureSmooth = smooth;
    SDL_UpdateTexture(texture, NULL, picture, w * 3);
    return 1;
}

/* --clean-movies: the 24-bit picture cleaned, near the window's size. A movie
 * changes 15 times a second: the same picture again is not done twice. */
static int show_movie(void)
{
    static PC_HOST uint8_t* last;
    static PC_HOST int lastSize, lastK;
    int w = 0, h = 0, winW = 0, winH = 0, x, y, outW = 0, outH = 0, k;
    const uint8_t* clean;
    if (!pc_gpu_snapshot(rgb, PC_VRAM_W * PC_VRAM_H * 3, &w, &h)) {
        return 0;
    }
    SDL_GetWindowSizeInPixels(window, &winW, &winH);
    pc_picture_area(winW, winH, &x, &y, &outW, &outH);
    k = SDL_clamp((outH + h - 1) / h, 2, PC_MOVIE_MAX);
    if (last == NULL || k != lastK || lastSize != w * h * 3 || !movieShown || SDL_memcmp(last, rgb, (size_t)lastSize) != 0) {
        clean = pc_movie_clean(rgb, w, h, k);
        if (clean == NULL || !show_picture(clean, (w & ~1) * k, (h & ~1) * k, 1)) {
            return 0;
        }
        lastK = k;
        lastSize = w * h * 3;
        if (last == NULL) {
            last = malloc(PC_VRAM_W * PC_VRAM_H * 3);
        }
        if (last != NULL) {
            SDL_memcpy(last, rgb, (size_t)lastSize);
        }
    }
    texW = w;
    texH = h;
    return 1;
}

PC_NO_CANARY void pc_window_picture(void)
{
    int w = texW, h = texH;
    if (window == NULL) {
        return;
    }
    if (!pc_state_trying) {
        pc_times_picture(pc_frames_shown());
    }
    int fresh;
    movieShown = pc_movie_on && pc_display.enabled && pc_display.rgb24 && show_movie();
    if (movieShown) {
        show_frame(texW, texH, 0);
        goto shown;
    }
    /* (With --vulkan a 24-bit movie is shown from the software GPU's
     * picture below: the same pixels.) */
    if (glContext != NULL && pc_gpu_gl_on && pc_display.enabled && pc_display.rgb24 && pc_display.w > 0 && pc_display.h > 0) {
        unsigned fbo;
        pc_gpu_gl_movie(pc_display.x, pc_display.y, pc_display.w, pc_display.h, &fbo);
        compare_pictures(fbo, 0, 0, 1);
        pc_present_gl_from_fbo(fbo, 0, 0, pc_display.w, pc_display.h);
        texW = pc_display.w;
        texH = pc_display.h;
        show_frame(texW, texH, 0);
        goto shown;
    }
    if (pc_gpu_gl_on && pc_display.enabled && !pc_display.rgb24 && pc_display.w > 0 && pc_display.h > 0) {
        unsigned fbo;
        int s;
        {
            static PC_HOST long selftestAt = -2;
            if (selftestAt == -2) {
                selftestAt = SDL_getenv("VS_GL_SELFTEST") ? atol(SDL_getenv("VS_GL_SELFTEST")) : -1;
            }
            if (selftestAt >= 0 && pc_frames_shown() == selftestAt) {
                pc_gpu_selftest();
            }
        }
        pc_gpu_gl_finish(&fbo, &s);
        compare_pictures(fbo, pc_display.x * s, pc_display.y * s, s);
        if (glContext == NULL) {
            int outW = 0, outH = 0;
            SDL_GetWindowSizeInPixels(window, &outW, &outH);
            vkPicture = pc_gpu_vk_picture(pc_display.x * s, pc_display.y * s, pc_display.w * s, pc_display.h * s,
                outW, outH, 0);
        } else {
            pc_present_gl_from_fbo(fbo, pc_display.x * s, pc_display.y * s, pc_display.w * s, pc_display.h * s);
        }
        if (glContext != NULL || vkPicture != NULL) {
            texW = pc_display.w;
            texH = pc_display.h;
            show_frame(texW, texH, 0);
            goto shown;
        }
    }
    fresh = pc_gpu_snapshot(rgb, PC_VRAM_W * PC_VRAM_H * 3, &w, &h) && w > 0 && h > 0;
    if (fresh && !show_picture(rgb, w, h, 0)) {
        return;
    }
    if (fresh) {
        texW = w;
        texH = h;
    }
    show_frame(w, h, 0);
shown:
    if (pc_between_on && !pc_state_trying) {
        begin_between();
    }
    if (pc_state_trying) {
        if (previewY != pc_display.y) {
            previewY = pc_display.y;
            ++previewFlips;
        }
        if (++previewFrames >= PREVIEW_MAX || previewFlips >= 2) {
            pc_editor_preview_done();
            pc_state_undo(); /* back in pc_window_wait */
        }
    }
}

PC_NO_CANARY void pc_window_wait(void)
{
    if (window == NULL) {
        return;
    }
    /* Pause in the editor: the game waits here, at a frame boundary, with
     * the host clock stopped so it resumes without catching up. */
    if (pc_editor_hold()) {
        int64_t heldAt = pc_clock_ns();
        while (pc_editor_hold()) {
            pc_window_poll_input();
            if (pc_editor_preview()) {
                int trial;
                pc_clock_resume(heldAt);
                trial = pc_state_try();
                if (trial == 1) {
                    previewFrames = previewFlips = 0;
                    previewY = pc_display.y;
                    pc_clock_trial(1);
                    return; /* the game runs on, until the undo above */
                }
                if (trial == 0) {
                    pc_clock_trial(0);
                }
            }
            show_frame(texW, texH, 0);
            SDL_Delay(15);
        }
        pc_clock_resume(heldAt);
    }
}

/* Draws the game's picture into its area with sharp-bilinear
 * scaling; falls back to a plain stretch if the GPU refuses a target. */
static void draw_sharp(SDL_Texture* picture)
{
    int winW = 0, winH = 0, x, y, outW, outH, k, kx, ky, w = picture->w, h = picture->h;
    if (!SDL_GetCurrentRenderOutputSize(renderer, &winW, &winH) || winW <= 0 || winH <= 0) {
        SDL_RenderTexture(renderer, picture, NULL, NULL);
        return;
    }
    pc_picture_area(winW, winH, &x, &y, &outW, &outH);
    SDL_FRect area = { (float)x, (float)y, (float)outW, (float)outH };
    /* Smallest whole factor that reaches the output size on both axes. */
    kx = (outW + w - 1) / w;
    ky = (outH + h - 1) / h;
    k = kx > ky ? kx : ky;
    if (k < 1) k = 1;
    if (picture == vkPicture ? w > outW || h > outH : textureSmooth) { /* --scale above the window's size: smoothed down */
        SDL_SetTextureScaleMode(picture, SDL_SCALEMODE_LINEAR);
        SDL_RenderTexture(renderer, picture, NULL, &area);
        return;
    }
    SDL_SetTextureScaleMode(picture, SDL_SCALEMODE_NEAREST);
    while (k > 1 && w * k > MAX_UPSCALED) --k;
    if (k == 1) {
        SDL_RenderTexture(renderer, picture, NULL, &area);
        return;
    }
    if (upscaled == NULL || upW != w * k || upH != h * k) {
        SDL_DestroyTexture(upscaled);
        upscaled = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA8888,
            SDL_TEXTUREACCESS_TARGET, w * k, h * k);
        if (upscaled == NULL) {
            upW = upH = 0;
            SDL_RenderTexture(renderer, picture, NULL, &area);
            return;
        }
        SDL_SetTextureScaleMode(upscaled, SDL_SCALEMODE_LINEAR);
        upW = w * k;
        upH = h * k;
    }
    /* Pass 1: whole-factor nearest-neighbour enlargement. */
    SDL_SetRenderTarget(renderer, upscaled);
    SDL_RenderTexture(renderer, picture, NULL, NULL);
    SDL_SetRenderTarget(renderer, NULL);
    /* Pass 2: smooth the small remaining step into its area. */
    SDL_RenderTexture(renderer, upscaled, NULL, &area);
}

void pc_window_close(void)
{
    size_t i;
    if (window == NULL) {
        return;
    }
    pc_editor_shutdown();
    for (i = 0; i < SDL_arraysize(gamepads); ++i) {
        if (gamepads[i] != NULL) {
            SDL_CloseGamepad(gamepads[i]);
            gamepads[i] = NULL;
        }
    }
    pc_gpu_vk_close();
    vkPicture = NULL;
    SDL_DestroyTexture(upscaled);
    upscaled = NULL;
    SDL_DestroyTexture(texture);
    SDL_DestroyRenderer(renderer);
    if (glContext != NULL) {
        SDL_GL_DestroyContext(glContext);
        glContext = NULL;
    }
    SDL_DestroyWindow(window);
    texture = NULL;
    renderer = NULL;
    window = NULL;
    free(rgb);
    rgb = NULL;
    SDL_Quit();
}
