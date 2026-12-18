/* Game window and input (SDL3).
 *
 * Shows the PS1 display area produced by the software GPU, scaled to the
 * window with a 4:3 picture (the PS1 output is 4:3 whatever its horizontal
 * resolution). This is the simple presentation path; the OpenGL and Vulkan
 * renderers will replace it.
 *
 * Input: keyboard and any SDL gamepad, merged into one PS1 digital pad.
 *   Keyboard: arrows = D-pad, X = Cross, C = Circle, S = Square,
 *   D = Triangle, Q = L1, E = R1, 1 = L2, 3 = R2, Enter = Start,
 *   Backspace = Select. F11 toggles full screen. Closing the window quits
 *   (Escape is deliberately not bound to quit: players press it to cancel).
 */
#include "pc_window.h"
#include "pc_gpu.h"
#include "pc_pad.h"
#include "pc_platform.h"

#include <SDL3/SDL.h>
#include <stdlib.h>

#define WINDOW_SCALE   3   /* initial size: 320x240 * 3 */
#define LOGICAL_W      640 /* 4:3 drawing area, letterboxed by SDL */
#define LOGICAL_H      480

static SDL_Window* window;
static SDL_Renderer* renderer;
static SDL_Texture* texture;
static int texW, texH;
static uint8_t* rgb; /* display snapshot, heap (see the 24-bit window check) */
static uint16_t keyboardButtons;
static SDL_Gamepad* gamepads[4];

typedef struct {
    SDL_Scancode key;
    uint16_t button;
} KeyBinding;

static const KeyBinding keyBindings[] = {
    { SDL_SCANCODE_UP, PC_BTN_UP },
    { SDL_SCANCODE_DOWN, PC_BTN_DOWN },
    { SDL_SCANCODE_LEFT, PC_BTN_LEFT },
    { SDL_SCANCODE_RIGHT, PC_BTN_RIGHT },
    { SDL_SCANCODE_X, PC_BTN_CROSS },
    { SDL_SCANCODE_C, PC_BTN_CIRCLE },
    { SDL_SCANCODE_S, PC_BTN_SQUARE },
    { SDL_SCANCODE_D, PC_BTN_TRIANGLE },
    { SDL_SCANCODE_Q, PC_BTN_L1 },
    { SDL_SCANCODE_E, PC_BTN_R1 },
    { SDL_SCANCODE_1, PC_BTN_L2 },
    { SDL_SCANCODE_3, PC_BTN_R2 },
    { SDL_SCANCODE_RETURN, PC_BTN_START },
    { SDL_SCANCODE_BACKSPACE, PC_BTN_SELECT },
};

typedef struct {
    SDL_GamepadButton button;
    uint16_t psx;
} PadBinding;

/* SDL names buttons by position: south = Cross, east = Circle, ... */
static const PadBinding padBindings[] = {
    { SDL_GAMEPAD_BUTTON_DPAD_UP, PC_BTN_UP },
    { SDL_GAMEPAD_BUTTON_DPAD_DOWN, PC_BTN_DOWN },
    { SDL_GAMEPAD_BUTTON_DPAD_LEFT, PC_BTN_LEFT },
    { SDL_GAMEPAD_BUTTON_DPAD_RIGHT, PC_BTN_RIGHT },
    { SDL_GAMEPAD_BUTTON_SOUTH, PC_BTN_CROSS },
    { SDL_GAMEPAD_BUTTON_EAST, PC_BTN_CIRCLE },
    { SDL_GAMEPAD_BUTTON_WEST, PC_BTN_SQUARE },
    { SDL_GAMEPAD_BUTTON_NORTH, PC_BTN_TRIANGLE },
    { SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, PC_BTN_L1 },
    { SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, PC_BTN_R1 },
    { SDL_GAMEPAD_BUTTON_LEFT_STICK, PC_BTN_L3 },
    { SDL_GAMEPAD_BUTTON_RIGHT_STICK, PC_BTN_R3 },
    { SDL_GAMEPAD_BUTTON_START, PC_BTN_START },
    { SDL_GAMEPAD_BUTTON_BACK, PC_BTN_SELECT },
};

int pc_window_open(void)
{
    /* Keep the default Ctrl-C/SIGTERM behaviour: SDL's handlers would only
     * queue a quit event, which a hung game never reads. */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        pc_log("window: SDL_Init failed: %s", SDL_GetError());
        return 0;
    }
    if (!SDL_CreateWindowAndRenderer("Vagrant Story", LOGICAL_W / 2 * WINDOW_SCALE,
            LOGICAL_H / 2 * WINDOW_SCALE, SDL_WINDOW_RESIZABLE, &window, &renderer)) {
        pc_log("window: cannot create the window: %s", SDL_GetError());
        SDL_Quit();
        return 0;
    }
    /* The game paces itself on the emulated vblank (timing.c), so the
     * renderer must not wait for the monitor as well. */
    SDL_SetRenderVSync(renderer, 0);
    SDL_SetRenderLogicalPresentation(renderer, LOGICAL_W, LOGICAL_H,
        SDL_LOGICAL_PRESENTATION_LETTERBOX);
    rgb = malloc(PC_VRAM_W * PC_VRAM_H * 3);
    if (rgb == NULL) {
        pc_fatal("window: out of memory");
    }
    pc_log("window: %s renderer", SDL_GetRendererName(renderer));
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
        for (b = 0; b < SDL_arraysize(padBindings); ++b) {
            if (SDL_GetGamepadButton(gamepads[i], padBindings[b].button)) {
                pressed |= padBindings[b].psx;
            }
        }
        /* Triggers are analog on modern pads: treat half travel as pressed. */
        if (SDL_GetGamepadAxis(gamepads[i], SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16384) {
            pressed |= PC_BTN_L2;
        }
        if (SDL_GetGamepadAxis(gamepads[i], SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16384) {
            pressed |= PC_BTN_R2;
        }
    }
    return pressed;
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
    }
    for (i = 0; i < SDL_arraysize(keyBindings); ++i) {
        if (keyBindings[i].key == k->scancode) {
            if (k->down) {
                keyboardButtons |= keyBindings[i].button;
            } else {
                keyboardButtons &= (uint16_t)~keyBindings[i].button;
            }
        }
    }
}

void pc_window_poll_input(void)
{
    SDL_Event e;
    if (window == NULL) {
        return;
    }
    while (SDL_PollEvent(&e)) {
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
    pc_pad_set_buttons((uint16_t)(keyboardButtons | gamepad_buttons()));
}

void pc_window_present(void)
{
    int w, h;
    if (window == NULL) {
        return;
    }
    pc_window_poll_input();
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);
    if (pc_gpu_snapshot(rgb, PC_VRAM_W * PC_VRAM_H * 3, &w, &h) && w > 0 && h > 0) {
        if (texture == NULL || w != texW || h != texH) {
            SDL_DestroyTexture(texture);
            texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGB24,
                SDL_TEXTUREACCESS_STREAMING, w, h);
            if (texture == NULL) {
                pc_log("window: cannot create a %dx%d texture: %s", w, h, SDL_GetError());
                return;
            }
            SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_NEAREST);
            texW = w;
            texH = h;
        }
        SDL_UpdateTexture(texture, NULL, rgb, w * 3);
        SDL_RenderTexture(renderer, texture, NULL, NULL); /* stretched to 4:3 */
    }
    SDL_RenderPresent(renderer);
}

void pc_window_close(void)
{
    size_t i;
    if (window == NULL) {
        return;
    }
    for (i = 0; i < SDL_arraysize(gamepads); ++i) {
        if (gamepads[i] != NULL) {
            SDL_CloseGamepad(gamepads[i]);
            gamepads[i] = NULL;
        }
    }
    SDL_DestroyTexture(texture);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    texture = NULL;
    renderer = NULL;
    window = NULL;
    free(rgb);
    rgb = NULL;
    SDL_Quit();
}
