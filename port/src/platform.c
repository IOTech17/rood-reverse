/* PC entry point: PS1 memory map, overlay jumps and logging. */
#define _GNU_SOURCE
#include "pc_clock.h"
#include "pc_assets.h"
#include "pc_audio.h"
#include "pc_card.h"
#include "pc_cd.h"
#include "pc_frame_dump.h"
#include "pc_gpu.h"
#include "pc_gpu_gl.h"
#include "pc_hud.h"
#include "pc_letters.h"
#include "pc_movie.h"
#include "pc_gte.h"
#include "pc_pad.h"
#include "pc_platform.h"
#include "pc_times.h"
#include "pc_settings.h"
#include "pc_mods.h"
#include "pc_texpack.h"
#include "pc_state.h"
#include "pc_steady.h"
#include "pc_timing.h"
#include "pc_window.h"
#include "pc_editor.h"
#include <errno.h>
#include <execinfo.h>
#include <limits.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

void vs_main_exec(void);
void vs_main_execTitle(void);
void vs_battle_exec(void);

/* Overlay load addresses, as in src/SLUS_010.40/overlay.s. The game
 * declares them `void* const[5]`: 4-byte PS1 pointers, also in the 64-bit
 * build (port/tools/ptr32.py), so they are defined here as 32-bit words. */
const uint32_t vs_overlay_slots[5] = {
    0x80068800, 0x800F9800, 0x80102800, 0x800F9800, 0x800F9800,
};

/* Guardrail: a runaway trace must not fill the disk (a full tmpfs /tmp
 * once took the desktop's screen locker down with it). After
 * VS_LOG_LIMIT_MB megabytes (default 512, 0 = no limit) the log stops. */
void pc_log(const char* fmt, ...)
{
    static PC_HOST long long written, limit = -1;
    va_list ap;
    int n;
    if (limit < 0) {
        const char* e = getenv("VS_LOG_LIMIT_MB");
        limit = (e != NULL ? atoll(e) : 512) * 1024 * 1024;
    }
    if (limit > 0 && written >= limit) {
        return;
    }
    va_start(ap, fmt);
    fputs("[vs] ", stderr);
    n = vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    written += (n > 0 ? n : 0) + 6;
    if (limit > 0 && written >= limit) {
        fprintf(stderr, "[vs] log: size limit reached (VS_LOG_LIMIT_MB), further messages dropped\n");
    }
}

void pc_fatal(const char* fmt, ...)
{
    va_list ap;
    fputs("[vs] fatal: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

void pc_stub_hit(const char* name) { pc_log("stub: %s", name); }

static void map_fixed(uint32_t base, uint32_t size, const char* what)
{
    void* p = mmap((void*)base, size, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != (void*)base) {
        pc_log("cannot map %s at 0x%08X", what, base);
        exit(1);
    }
}

/* Appends `v` in hexadecimal (async-signal-safe, unlike snprintf). */
static char* put_hex(char* p, uintptr_t v)
{
    int shift;
    *p++ = '0';
    *p++ = 'x';
    for (shift = (int)sizeof v * 8 - 4; shift >= 0; shift -= 4) {
        *p++ = "0123456789abcdef"[(v >> shift) & 0xF];
    }
    return p;
}

/* Prints the signal, the fault address and a raw backtrace (resolve the
 * addresses with addr2line -e vagrantstory). Only async-signal-safe calls are
 * made: backtrace() is safe here because install_crash_handler calls it once
 * beforehand, which loads libgcc while it is still safe to do so. Runs on an
 * alternate stack so a stack overflow is reported too. */
static void crash_handler(int sig, siginfo_t* info, void* ctx)
{
    static const char msg[] = "\n[vs] fatal signal, backtrace:\n";
    void* frames[64];
    char line[64];
    char* p = line;
    int n;
    (void)ctx;
    if (write(STDERR_FILENO, msg, sizeof msg - 1) < 0) {
        _exit(128 + sig);
    }
    memcpy(p, "[vs] signal ", 12);
    p += 12;
    if (sig >= 10) {
        *p++ = (char)('0' + sig / 10);
    }
    *p++ = (char)('0' + sig % 10);
    memcpy(p, " at address ", 12);
    p += 12;
    p = put_hex(p, (uintptr_t)info->si_addr);
    *p++ = '\n';
    if (write(STDERR_FILENO, line, (size_t)(p - line)) < 0) {
        _exit(128 + sig);
    }
    n = backtrace(frames, 64);
    backtrace_symbols_fd(frames, n, STDERR_FILENO);
    _exit(128 + sig);
}

static void install_crash_handler(void)
{
    static char altStack[64 * 1024];
    stack_t ss;
    struct sigaction sa;
    void* warmup[1];

    backtrace(warmup, 1); /* see crash_handler */

    ss.ss_sp = altStack;
    ss.ss_size = sizeof altStack;
    ss.ss_flags = 0;
    sigaltstack(&ss, NULL);

    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    /* abort(), failed fortify checks, and the QA tool's hang watchdog
     * (port/tools/qa_play.py sends SIGABRT to see where the game is stuck). */
    sigaction(SIGABRT, &sa, NULL);
}

/* End of the executable's data, from the linker. */
extern char _end[];

/* The game keeps 24-bit pointers (ordering-table links, DMA chains) and
 * rebuilds them as 0x80000000 | addr. Anything it points at -- emulated RAM
 * and every global of the game, which is linked at 0x80400000 -- must
 * therefore stay below 0x81000000. Large port-only buffers go on the heap
 * for this reason; this check catches the mistake at startup instead of as
 * random corruption later. */
#define PC_24BIT_LIMIT 0x81000000u

__attribute__((constructor)) static void pc_memory_init(void)
{
    if ((uintptr_t)_end > PC_24BIT_LIMIT) {
        pc_fatal("executable data ends at %p, past the 24-bit address window (0x%X); "
                 "move large static buffers to the heap",
            (void*)_end, PC_24BIT_LIMIT);
    }
    map_fixed(PC_PSX_RAM_BASE, PC_PSX_RAM_SIZE, "PS1 RAM");
    map_fixed(PC_SCRATCH_BASE, PC_SCRATCH_SIZE, "scratchpad and I/O ports");
}

/* gcc 2.x startup hook called by vs_main_exec: nothing to do on PC. */
void __main(void) {}

/* The PS1 code saves the stack pointer once (vs_overlay_getSp) and later
 * resets it while tail-jumping to the title or battle loop. On PC we unwind
 * to game_main() and call the target from there. A PcContext, not a jmp_buf:
 * it is part of save states, and glibc scrambles jmp_buf pointers with a
 * per-process key. */
static PcContext pc_top;
static void (*pc_next)(void);

void vs_overlay_getSp(void* save) { (void)save; }

void vs_overlay_jumpToTitle(void* save)
{
    (void)save;
    pc_next = vs_main_execTitle;
    pc_ctx_jump(&pc_top, 1);
}

void vs_overlay_jumpToBattle(void* save)
{
    (void)save;
    pc_next = vs_battle_exec;
    pc_ctx_jump(&pc_top, 1);
}

/* Busy-wait of 4096 nops on the PS1. */
void vs_overlay_wait(void) {}

/* Default disc location, relative to the working directory (the repo root
 * in development: the matching build expects the dump there too). */
#define DEFAULT_DISC "disks/SLUS-01040.bin"

/* Default memory card for windowed runs (tests run headless, so they never
 * touch the player's saves unless given --memcard1). */
#define DEFAULT_CARD_DESC "$XDG_DATA_HOME/vagrantstory/memcard1.mcd"

static const char* default_card_path(void)
{
    static PC_HOST char path[1024];
    const char* data = getenv("XDG_DATA_HOME");
    const char* home = getenv("HOME");
    if (data != NULL && *data == '/') {
        snprintf(path, sizeof path, "%s/vagrantstory/memcard1.mcd", data);
    } else if (home != NULL && *home != '\0') {
        snprintf(path, sizeof path, "%s/.local/share/vagrantstory/memcard1.mcd", home);
    } else {
        return NULL;
    }
    return path;
}

#define DEFAULT_STATE_DESC "$XDG_DATA_HOME/vagrantstory/quicksave.vss"

#define SETTINGS_DESC "$XDG_CONFIG_HOME/vagrantstory/settings.ini"

static void usage(const char* argv0)
{
    fprintf(stderr,
        "usage: %s [--disc PATH] [--headless] [--dump-frames DIR] [--dump-every N] [--dump-from F]\n"
        "          [--max-frames N] [--dump-vram FILE] [--memcard1 FILE] [--memcard2 FILE]\n"
        "          [--load-state FILE] [--save-state-at FRAME FILE] [--load-state-at FRAME FILE]\n"
        "  --disc PATH        raw MODE2/2352 image of your SLUS-01040 disc, its .cue, or\n"
        "                     the folder it is in (default: $VS_DISC, then the one of the\n"
        "                     settings, then " DEFAULT_DISC ")\n"
        "  --setup            choose the game files and settings in a window, then play\n"
        "                     (opens by itself when there is no usable disc; also in\n"
        "                     the editor's Game menu)\n"
        "  --set NAME=VALUE   one setting for this run, by its name in the settings file\n"
        "                     (" SETTINGS_DESC "); the options\n"
        "                     below also win over the file\n"
        "  --no-settings      ignore the settings file (tests, --headless and\n"
        "                     --bot-state, always do)\n"
        "  --fullscreen       start in full screen (F11 switches)\n"
        "  --headless         no window or sound (for tests; use with --dump-*)\n"
        "  --editor           open the editor (F1) at start\n"
        "  --gl               draw with the OpenGL 3.3 renderer\n"
        "  --vulkan           draw with the Vulkan renderer (takes the options of --gl)\n"
        "  --scale N          its resolution: N x the PS1's (default 1)\n"
        "  --ps1-colours      colours and blending of the PS1, 5 bits each (with --gl)\n"
        "  --antialias N      smooth polygon edges, N = 2, 4 or 8 samples (with --gl)\n"
        "  --gl-sw            an OpenGL window showing the software GPU's picture\n"
        "  --texture-filter [TYPE]\n"
        "                     smooth the game's textures (with --gl): bilinear (default),\n"
        "                     trilinear (also averages far ones: less shimmer) or off\n"
        "  --anisotropy N     with a texture filter: 2, 4, 8 or 16 samples along slanted\n"
        "                     floors and walls, which stay clearer in the distance\n"
        "  --steady-textures  textures follow the 3D surfaces exactly: no bending, no jitter\n"
        "                     (with --gl or --vulkan)\n"
        "  --in-between       a picture between every two of the game's: 60 a second\n"
        "  --smooth-text      letters, text boxes and lines at the picture's resolution\n"
        "                     (with --gl or --vulkan, above --scale 1)\n"
        "  --clean-movies     the movies without blocks and ripples, enlarged smoothly\n"
        "  --aspect W:H       picture shape, e.g. 16:9 (3D shows more of the world; default 4:3)\n"
        "  --hud-4-3          with --aspect and --gl: the HUD, menus, text boxes, the title\n"
        "                     and movies keep their 4:3 shape\n"
        "  --fast-loading     rooms, menus and the like load without the drive's waits\n"
        "  --texture-dump DIR save each texture the game draws with as DIR/<name>.png (with --gl)\n"
        "  --texture-pack DIR draw with DIR/<name>.png where present, at any size (with --gl)\n"
        "  --edits FILE       apply saved editor edits (room edits each time their room loads)\n"
        "  --mod DIR          files of DIR replace the disc's files of the same path\n"
        "                     (DIR/MAP/MAP009.MPD for MAP/MAP009.MPD): new or edited rooms\n"
        "  --disc-extract PATH OUT\n"
        "                     copy a file of the disc (e.g. MAP/MAP009.MPD) and exit\n"
        "  --window-shot F FILE  save the whole window (editor included) at frame F (PPM)\n"
        "  --times FILE       what each picture costs, for port/tools/bench.py; also\n"
        "                     allows --deterministic in a window: no waiting\n"
        "  --deterministic    with --headless: virtual time, so a run depends only\n"
        "                     on its input (reproducible tests), at full CPU speed\n"
        "  --fast             with --deterministic: test mode that skips drawing\n"
        "                     (game, sound and timing unchanged) except before\n"
        "                     dumped frames: about 10x faster bot and QA runs\n"
        "  --qa-hp N          QA only: Ashley's max and current HP set to N (to\n"
        "                     measure attacks that would kill him)\n"
        "  --qa-hp-room Z/R   QA only: --qa-hp only in that room; the real max HP\n"
        "                     comes back on leaving it\n"
        "  --qa-arts-ready    QA only: the next kill that counts teaches the next\n"
        "                     break art of the equipped weapon type\n"
        "  --qa-mp N          QA only (cheat): Ashley's max and current MP set to N\n"
        "  --qa-one-hit       QA only (cheat): enemies' HP held at 1 (any hit kills)\n"
        "  --qa-learn LIST    QA only (cheat): learn these action ids, e.g.\n"
        "                     22-53,96 (spells, abilities, break arts) or all\n"
        "  --qa-dump-actions  QA only: print the 256 actions once in game\n"
        "  --dump-audio FILE  also write the game's audio to a WAV file\n"
        "  --press LIST       scripted input for tests: FRAME:BUTTON[+BUTTON][,...]\n"
        "                     e.g. 1800:start,1900:cross (held for 4 frames);\n"
        "                     FRAME:BUTTON/HOLD holds for HOLD frames (1-3600)\n"
        "  --press-file FILE  same list read from FILE (commas or one per line)\n"
        "  --dither           PS1 dithering (off by default: it shows as a dot grid\n"
        "                     when the picture is enlarged)\n"
        "  --bot-state PATH   with --bot-input: lockstep link to a test bot; each\n"
        "  --bot-input PATH   frame, state is written to the first and buttons\n"
        "                     read from the second (usually FIFOs)\n"
        "  --emu-layout       print the game structure offsets the emulator bridge\n"
        "                     needs (JSON, port/tools/emu/bridge.lua) and exit\n"
        "  --dump-frames DIR  write displayed frames as PPM images into DIR\n"
        "  --dump-every N     only dump every N-th frame (default 1)\n"
        "  --dump-from F      start dumping at frame F (default 0)\n"
        "  --max-frames N     exit after N displayed frames (for tests)\n"
        "  --dump-vram FILE   with --max-frames: write the VRAM as PPM on exit\n"
        "  --memcard1 FILE    memory card in slot 1: a raw 128 KiB .mcd image, the\n"
        "                     format of PS1 emulators (created blank if missing);\n"
        "                     default " DEFAULT_CARD_DESC ",\n"
        "                     none with --headless; \"none\" = empty slot\n"
        "  --memcard2 FILE    memory card in slot 2 (default: empty)\n"
        "  --load-state FILE  start from a save state (written by this same build)\n"
        "  --save-state-at FRAME FILE\n"
        "                     write a save state once FRAME frames were shown\n"
        "  --load-state-at FRAME FILE\n"
        "                     load a save state once FRAME frames were shown\n"
        "  In the window, F5 saves a state and F9 loads it (" DEFAULT_STATE_DESC ").\n",
        argv0);
}

/* For the editor (pc_platform.h). */
PC_HOST const char* pc_disc_path;
PC_HOST const char* pc_mod_dir;

static PC_HOST long maxFrames;   /* 0 = run until the game exits */

/* --press / --press-file: scripted button presses for automated tests.
 * Each press holds its buttons for `hold` displayed frames (default
 * PRESS_FRAMES). The list grows as needed, up to MAX_PRESSES entries. */
#define MAX_PRESSES  200000
#define PRESS_FRAMES 4
#define MAX_HOLD     3600
typedef struct {
    long frame;
    long hold;
    uint16_t buttons;
} Press;
static PC_HOST Press* presses;
static PC_HOST int pressCount, pressCapacity;

static const struct {
    const char* name;
    uint16_t bit;
} buttonNames[] = {
    { "up", PC_BTN_UP }, { "down", PC_BTN_DOWN }, { "left", PC_BTN_LEFT },
    { "right", PC_BTN_RIGHT }, { "cross", PC_BTN_CROSS }, { "circle", PC_BTN_CIRCLE },
    { "square", PC_BTN_SQUARE }, { "triangle", PC_BTN_TRIANGLE }, { "l1", PC_BTN_L1 },
    { "r1", PC_BTN_R1 }, { "l2", PC_BTN_L2 }, { "r2", PC_BTN_R2 },
    { "start", PC_BTN_START }, { "select", PC_BTN_SELECT },
};

/* Parses "FRAME:BUTTON[+BUTTON...][/HOLD][,FRAME:...]", e.g. "1800:start" or
 * "2000:up+cross/30" (held for 30 frames). Newlines also separate entries
 * (for --press-file). */
static int parse_presses(const char* spec)
{
    const char* p = spec;
    while (*p != '\0') {
        char* end;
        long frame = strtol(p, &end, 10);
        uint16_t buttons = 0;
        long hold = PRESS_FRAMES;
        if (end == p || *end != ':' || frame < 0 || frame > LONG_MAX - MAX_HOLD
            || *p < '0' || *p > '9' || pressCount >= MAX_PRESSES) {
            return 0;
        }
        p = end + 1;
        for (;;) {
            size_t len = strcspn(p, "+,/\n");
            size_t i;
            int found = 0;
            for (i = 0; i < sizeof buttonNames / sizeof buttonNames[0]; ++i) {
                if (strlen(buttonNames[i].name) == len && strncmp(p, buttonNames[i].name, len) == 0) {
                    buttons |= buttonNames[i].bit;
                    found = 1;
                }
            }
            if (!found) {
                return 0;
            }
            p += len;
            if (*p != '+') {
                break;
            }
            ++p;
        }
        if (*p == '/') {
            hold = strtol(p + 1, &end, 10);
            if (end == p + 1 || p[1] < '0' || p[1] > '9' || hold < 1 || hold > MAX_HOLD) {
                return 0;
            }
            p = end;
        }
        if (pressCount == pressCapacity) {
            int cap = pressCapacity ? pressCapacity * 2 : 64;
            Press* grown = realloc(presses, (size_t)cap * sizeof *grown);
            if (grown == NULL) {
                return 0;
            }
            presses = grown;
            pressCapacity = cap;
        }
        presses[pressCount].frame = frame;
        presses[pressCount].hold = hold;
        presses[pressCount].buttons = buttons;
        ++pressCount;
        if (*p == ',') {
            ++p;
            if (*p == '\0') {
                return 0; /* trailing comma */
            }
        } else if (*p == '\n' || *p == '\r') {
            while (*p == '\n' || *p == '\r') {
                ++p; /* line end and blank lines (a final newline is fine) */
            }
        } else if (*p != '\0') {
            return 0;
        }
    }
    return 1;
}

/* --press-file: reads the whole file (at most 8 MiB) and parses it like
 * --press. */
static int load_press_file(const char* path)
{
    enum { MAX_FILE = 8 * 1024 * 1024 };
    FILE* f = fopen(path, "rb");
    char* text;
    size_t n;
    int ok;
    if (f == NULL) {
        fprintf(stderr, "--press-file: cannot open %s\n", path);
        return 0;
    }
    text = malloc(MAX_FILE + 1);
    if (text == NULL) {
        fclose(f);
        return 0;
    }
    n = fread(text, 1, MAX_FILE + 1, f);
    fclose(f);
    if (n > MAX_FILE) {
        fprintf(stderr, "--press-file: %s is larger than 8 MiB\n", path);
        free(text);
        return 0;
    }
    text[n] = '\0';
    ok = parse_presses(text);
    if (!ok) {
        fprintf(stderr, "--press-file: invalid entry in %s\n", path);
    }
    free(text);
    return ok;
}

static void apply_presses(long frame)
{
    uint16_t held = 0;
    int i;
    for (i = 0; i < pressCount; ++i) {
        if (frame >= presses[i].frame && frame < presses[i].frame + presses[i].hold) {
            held |= presses[i].buttons;
        }
    }
    pc_pad_set_script_buttons(held);
}
static PC_HOST const char* vramDumpPath; /* --dump-vram: written when exiting */
static long framesShown; /* machine state: a loaded state continues its count */
static PC_HOST int editsLoaded; /* --edits */
static PC_HOST int glScale = 1, glExact, glChosen; /* --gl (1) or --vulkan (2), --scale, --ps1-colours */
static PC_HOST int startMarked; /* see mark_start */

static int flipping;     /* showing the frame counted last */
long pc_frames_shown(void) { return framesShown - flipping; }

/* --fast (tests only): no pixels are drawn (nor movie frames decoded),
 * except in the frames leading up to a dumped frame or to the --dump-vram
 * exit. The game itself (logic, sound, CD, timing) runs unchanged: a bot run
 * gives the same state every frame and the same audio as without --fast.
 * Dumped frames are previews: some effects blend over older frames, and
 * some screen areas keep pixels drawn long before, so a few dumps differ
 * from a normal run (5 of 39 in a 19500-frame bot run with 30 frames drawn
 * before each). For exact pictures, replay from a save state without it. */
#define FAST_DRAWN_BEFORE 30 /* frames drawn before each dumped frame (1 s) */
static PC_HOST int fastMode;

static void update_fast_mode(void)
{
    long next = framesShown; /* index of the next displayed frame */
    long i;
    int draw = 0;
    if (!fastMode) {
        return;
    }
    for (i = 0; i < FAST_DRAWN_BEFORE && !draw; ++i) {
        draw = pc_frame_dump_wanted(next + i);
    }
    if (vramDumpPath != NULL && maxFrames > 0 && next + FAST_DRAWN_BEFORE >= maxFrames) {
        draw = 1;
    }
    pc_gpu_skip_pixels = !draw;
}

/* Parses a positive decimal integer option value; 0 on error. */
static long parse_count(const char* s)
{
    char* end;
    long v = strtol(s, &end, 10);
    return (end != s && *end == '\0' && v > 0) ? v : 0;
}

/* A file that exists only while a hardware renderer from the settings file
 * starts: found at the next start, its driver took the game down. */
static void clear_start_mark(void)
{
    if (startMarked) {
        remove(pc_config_path("starting"));
        startMarked = 0;
    }
}

static void mark_start(void)
{
    const char* path = pc_config_path("starting");
    FILE* f = path != NULL ? fopen(path, "w") : NULL;
    if (f != NULL) {
        fclose(f);
        startMarked = 1;
        atexit(clear_start_mark);
    }
}

/* Runs after every VSync wait: one displayed frame. */
/* --bot-state / --bot-input: lockstep link to a test bot (port/tools/
 * bot.py). After every shown frame the game writes one line of JSON game
 * state (port/game/bot_state.c) and waits for one line back: the buttons to
 * hold (PC_BTN_* bits, decimal). EOF or a malformed line ends the run. */
int pc_bot_state(char* buf, int cap, long frame); /* port/game/bot_state.c */
extern int pc_qa_arts_ready;                       /* port/game/bot_state.c */
extern int pc_qa_hp;                               /* port/game/bot_state.c */
extern int pc_qa_hp_zone, pc_qa_hp_room;           /* port/game/bot_state.c */
extern int pc_qa_dump_actions;                     /* port/game/bot_state.c */
extern int pc_qa_mp;                               /* port/game/bot_state.c */
extern int pc_qa_one_hit;                          /* port/game/bot_state.c */
void pc_qa_learn_parse(const char* list);          /* port/game/bot_state.c */
int pc_emu_layout(char* buf, int cap); /* port/game/emu_layout.c */
void pc_overlay_data_init(void); /* overlay_data.c */
static PC_HOST FILE* botState;
static PC_HOST FILE* botInput;

/* The bot link is gone (bot exited, or sent garbage): the run was driven by
 * the bot, so end it cleanly rather than leave an orphaned game running
 * (exit() still finalises the WAV dump and closes the window). */
static void bot_detach(const char* why, int code)
{
    pc_log("bot: %s, ending the run", why);
    if (botState != NULL) {
        fclose(botState);
    }
    if (botInput != NULL) {
        fclose(botInput);
    }
    botState = botInput = NULL;
    exit(code);
}

static void bot_exchange(long frame)
{
    static PC_HOST char line[65536]; /* a room's tile map can take 8 KiB; ending
                                      * zone 66 overflowed 16 KiB */
    char* end;
    long buttons;
    pc_bot_state(line, (int)sizeof line, frame);
    if (fprintf(botState, "%s\n", line) < 0 || fflush(botState) != 0) {
        bot_detach("state pipe closed", 0);
        return;
    }
    if (fgets(line, sizeof line, botInput) == NULL) {
        bot_detach("input pipe closed", 0);
        return;
    }
    if (strchr(line, '\n') == NULL) { /* longer than any valid reply */
        bot_detach("input line too long", 2);
        return;
    }
    buttons = strtol(line, &end, 10);
    if (*end == '\r') {
        ++end; /* tolerate CRLF line endings */
    }
    if (end == line || *end != '\n' || buttons < 0 || buttons > 0xFFFF) {
        bot_detach("malformed input line", 2);
        return;
    }
    pc_pad_set_script_buttons((uint16_t)buttons);
}

/* Render check: the PS1 game draws into a hidden buffer and shows the
 * other one, so anything drawn where the picture is shown means a torn or
 * half-drawn frame. Logged with the frame number so QA runs can flag it and
 * a deterministic replay can stop on it. Uploads (movies) are not drawing
 * and are not reported. */
static void check_render(long frame)
{
    PcDisplayWrites w;
    pc_gpu_take_display_writes(&w);
    if (w.draws > 0) {
        pc_log("render: frame %ld: %d primitives drawn into the displayed area "
               "(VRAM %d,%d-%d,%d; display at %d,%d %dx%d)",
            frame, w.draws, w.x0, w.y0, w.x1, w.y1, pc_display.x, pc_display.y,
            pc_display.w, pc_display.h);
    }
}

/* VS_TRY_AT=F:N (QA): at frame F, N frames of a trial run, then undone: the
 * run must go on exactly as without it. */
static void try_test(void)
{
    static PC_HOST int left = -1;
    static PC_HOST long at = -2;
    if (at == -2) {
        const char* e = getenv("VS_TRY_AT");
        at = -1;
        if (e == NULL || sscanf(e, "%ld:%d", &at, &left) != 2) {
            at = -1;
        }
    }
    if (pc_state_trying && left >= 0 && --left < 0) {
        pc_state_undo();
    }
    if (at >= 0 && framesShown == at) {
        int r;
        at = -1;
        r = pc_state_try();
        if (r == 1) {
            pc_clock_trial(1);
        } else if (r == 0) {
            pc_clock_trial(0);
        }
    }
}

static void end_run(void)
{
    if (maxFrames > 0 && framesShown >= maxFrames) {
        pc_log("reached --max-frames %ld, exiting", maxFrames);
        if (vramDumpPath != NULL) {
            pc_vram_dump(vramDumpPath);
        }
        exit(0);
    }
}

/* The game flips after its wait: the frame of present_frame is shown now. */
static PC_NO_CANARY void flip_frame(void)
{
    flipping = 1;
    if (pc_state_trying) {
        pc_window_picture();
        flipping = 0;
        return;
    }
    if (pc_gpu_wire_on) {
        pc_gpu_wire_frame();
    }
    pc_window_picture();
    pc_frame_dump_frame();
    flipping = 0;
    end_run();
}

static PC_NO_CANARY void present_frame(void)
{
    int flip = pc_timing_flip_due(); /* shown by flip_frame */
    if (pc_state_trying) { /* a trial run leaves no trace */
        if (!flip) {
            pc_window_picture();
        }
        try_test();
        ++framesShown;
        return;
    }
    if (pressCount > 0) {
        apply_presses(framesShown);
    }
    if (editsLoaded) {
        pc_editor_tick(); /* before the bot reads the frame's state */
    }
    if (botState != NULL) {
        bot_exchange(framesShown); /* the bot's buttons win over --press */
    }
    check_render(framesShown);
    pc_window_poll_input();
    if (flip) {
        pc_window_wait();
    } else {
        if (pc_gpu_wire_on) {
            pc_gpu_wire_frame(); /* the editor's wireframe of this frame */
        }
        pc_window_picture();
        pc_window_wait();
        pc_frame_dump_frame();
    }
    ++framesShown; /* counted always: --press relies on it */
    try_test();
    if (pc_state_trying) {
        return;
    }
    pc_state_frame(framesShown); /* may save, or load another state */
    update_fast_mode();
    if (!flip) {
        end_run();
    }
    if (startMarked && framesShown >= 60) {
        clear_start_mark();
    }
}

/* Asks for the whole program file now: code used for the first time in the
 * middle of a scene would wait for the PC's disk. */
static void read_program(void)
{
    int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        posix_fadvise(fd, 0, 0, POSIX_FADV_WILLNEED);
        close(fd);
    }
}

/* The settings file's values, before the command line's. */
static void apply_settings(const PcSettings* s)
{
    glChosen = s->renderer;
    glScale = s->scale;
    glExact = s->ps1Colours;
    if (glChosen) {
        pc_window_use_gl(glChosen, glScale, glExact);
    }
    pc_gpu_gl_samples = s->antialias;
    pc_gpu_gl_filter = s->textureFilter;
    pc_gpu_gl_aniso = s->anisotropy > 1 ? s->anisotropy : 1;
    pc_steady_shown = s->steadyTextures;
    pc_between_on = s->inBetween;
    pc_letters_on = s->smoothText;
    pc_movie_on = s->cleanMovies;
    pc_gpu_dither_enabled = s->dither;
    pc_aspect_w = s->aspectW;
    pc_aspect_h = s->aspectH;
    pc_hud_on = s->hud43;
    pc_window_fullscreen(s->fullscreen);
    pc_cd_fast = s->fastLoading;
    pc_window_buttons(s->keys, s->pads);
    pc_pad_sticks = s->sticks;
    pc_pad_dead_zone = s->deadZone;
    pc_pad_camera_speed = s->cameraSpeed;
    pc_pad_invert_x = s->invertX;
    pc_pad_invert_y = s->invertY;
}

/* The setup window, then the game in a fresh process image (exec) with the
 * saved settings. Returns the exit code when the player quits, or -1 when
 * no window can be opened. */
static int run_setup(PcSettings* s, const char* notice, char** argv)
{
    static PC_HOST char settingsPath[1024];
    PcSetupHost host = { pc_settings_set, pc_settings_default, pc_settings_key_free, pc_settings_save, pc_disc_check, pc_disc_verify, NULL,
        default_card_path(), notice };
    const char* path = pc_config_path("settings.ini");
    int result, from, to = 1;
    if (path != NULL) {
        snprintf(settingsPath, sizeof settingsPath, "%s", path);
        host.settingsPath = settingsPath;
    }
    result = pc_setup_run(s, &host);
    if (result != 1) {
        return result;
    }
    for (from = 1; argv[from] != NULL; ++from) {
        if (strcmp(argv[from], "--setup") != 0) {
            argv[to++] = argv[from];
        }
    }
    argv[to] = NULL;
    unsetenv("VS_SETUP_TEST");
    execv("/proc/self/exe", argv);
    pc_log("cannot start the game: %s", strerror(errno));
    return 1;
}

/* The game's entry, run by pc_state_run. Later jumps between the title and
 * battle loops come back here (see vs_overlay_jumpTo*). */
static PC_NO_CANARY void game_main(void)
{
    if (pc_ctx_save(&pc_top) == 0) {
        vs_main_exec();
        return;
    }
    for (;;) {
        void (*next)(void) = pc_next;
        if (pc_ctx_save(&pc_top) == 0) {
            next();
            return;
        }
    }
}

int main(int argc, char** argv)
{
    const char* disc = getenv("VS_DISC");
    const char* modDir = NULL; /* --mod */
    const char* extractPath = NULL, *extractOut = NULL; /* --disc-extract */
    const char* dumpDir = NULL;
    long dumpEvery = 1;
    long dumpFrom = 0;
    int headless = 0;
    int deterministic = 0; /* --deterministic */
    const char* botStatePath = NULL;
    const char* botInputPath = NULL;
    const char* audioDumpPath = NULL;
    const char* card1 = NULL;
    const char* card2 = NULL;
    int card1Given = 0;
    const char* loadState = NULL;
    static PC_HOST PcSettings settings;
    static PC_HOST char image[1024];
    char message[512];
    const char* notice = NULL;
    const char* packDir = NULL; /* --texture-pack */
    int setup = 0, useSettings = 1, discGiven, discState, i;

    /* First what decides on the settings file, then the file, then --set. */
    for (i = 1; i < argc; ++i) {
        headless |= strcmp(argv[i], "--headless") == 0;
        setup |= strcmp(argv[i], "--setup") == 0;
        useSettings &= strcmp(argv[i], "--no-settings") != 0 && strcmp(argv[i], "--bot-state") != 0;
    }
    pc_settings_default(&settings);
    if (useSettings && !headless) {
        pc_settings_load(&settings);
    }
    for (i = 1; i + 1 < argc; ++i) {
        if (strcmp(argv[i], "--set") == 0) {
            char name[32];
            const char* value = strchr(argv[++i], '=');
            snprintf(name, sizeof name, "%.*s", value ? (int)(value - argv[i]) : 0, argv[i]);
            if (value == NULL || !pc_settings_set(&settings, name, value + 1)) {
                fprintf(stderr, "--set: %s is not a setting (NAME=VALUE, see " SETTINGS_DESC ")\n", argv[i]);
                return 2;
            }
        }
    }
    apply_settings(&settings);
    if (settings.texturePack[0] != '\0') {
        packDir = settings.texturePack;
    }

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--disc") == 0 && i + 1 < argc) {
            disc = argv[++i];
        } else if (strcmp(argv[i], "--dump-audio") == 0 && i + 1 < argc) {
            audioDumpPath = argv[++i];
        } else if (strcmp(argv[i], "--press") == 0 && i + 1 < argc) {
            if (!parse_presses(argv[++i])) {
                usage(argv[0]);
                return 2;
            }
        } else if (strcmp(argv[i], "--dither") == 0) {
            pc_gpu_dither_enabled = 1;
        } else if (strcmp(argv[i], "--bot-state") == 0 && i + 1 < argc) {
            botStatePath = argv[++i];
        } else if (strcmp(argv[i], "--bot-input") == 0 && i + 1 < argc) {
            botInputPath = argv[++i];
        } else if (strcmp(argv[i], "--press-file") == 0 && i + 1 < argc) {
            if (!load_press_file(argv[++i])) {
                return 2;
            }
        } else if (strcmp(argv[i], "--emu-layout") == 0) {
            char layout[8192]; /* the layout JSON is ~2.3 KiB and growing */
            pc_emu_layout(layout, (int)sizeof layout);
            printf("%s\n", layout);
            return 0;
        } else if (strcmp(argv[i], "--headless") == 0 || strcmp(argv[i], "--setup") == 0
                   || strcmp(argv[i], "--no-settings") == 0) {
            /* read above */
        } else if (strcmp(argv[i], "--set") == 0 && i + 1 < argc) {
            ++i; /* read above */
        } else if (strcmp(argv[i], "--fullscreen") == 0) {
            pc_window_fullscreen(1);
        } else if (strcmp(argv[i], "--probe") == 0 && i + 1 < argc) {
            return pc_window_probe(strcmp(argv[i + 1], "vulkan") == 0 ? 2 : 1) ? 0 : 1;
        } else if (strcmp(argv[i], "--mod") == 0 && i + 1 < argc) {
            modDir = argv[++i];
        } else if (strcmp(argv[i], "--disc-extract") == 0 && i + 2 < argc) {
            extractPath = argv[++i];
            extractOut = argv[++i];
        } else if (strcmp(argv[i], "--edits") == 0 && i + 1 < argc) {
            if (!pc_editor_load_edits(argv[++i])) {
                fprintf(stderr, "--edits: cannot read %s\n", argv[i]);
                return 2;
            }
            editsLoaded = 1;
        } else if (strcmp(argv[i], "--gl") == 0 || strcmp(argv[i], "--vulkan") == 0) {
            glChosen = argv[i][2] == 'v' ? 2 : 1;
            pc_window_use_gl(glChosen, glScale, glExact);
        } else if (strcmp(argv[i], "--gl-sw") == 0) {
            glChosen = 0;
            pc_window_use_gl(0, 1, 0);
        } else if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc) {
            glScale = atoi(argv[++i]);
            if (glChosen) {
                pc_window_use_gl(glChosen, glScale, glExact);
            }
        } else if (strcmp(argv[i], "--antialias") == 0 && i + 1 < argc) {
            pc_gpu_gl_samples = atoi(argv[++i]);
            if (pc_gpu_gl_samples != 2 && pc_gpu_gl_samples != 4 && pc_gpu_gl_samples != 8) {
                fprintf(stderr, "--antialias: 2, 4 or 8\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--steady-textures") == 0) {
            pc_steady_shown = 1;
        } else if (strcmp(argv[i], "--times") == 0 && i + 1 < argc) {
            if (!pc_times_open(argv[++i])) {
                pc_log("--times: cannot write %s", argv[i]);
                return 1;
            }
        } else if (strcmp(argv[i], "--in-between") == 0) {
            pc_between_on = 1;
        } else if (strcmp(argv[i], "--smooth-text") == 0) {
            pc_letters_on = 1;
        } else if (strcmp(argv[i], "--clean-movies") == 0) {
            pc_movie_on = 1;
        } else if (strcmp(argv[i], "--fast-loading") == 0) {
            pc_cd_fast = 1;
        } else if (strcmp(argv[i], "--hud-4-3") == 0) {
            pc_hud_on = 1;
        } else if (strcmp(argv[i], "--gl-exact") == 0 || strcmp(argv[i], "--ps1-colours") == 0) {
            glExact = 1;
            if (glChosen) {
                pc_window_use_gl(glChosen, glScale, glExact);
            }
        } else if (strcmp(argv[i], "--texture-filter") == 0) {
            PcSettings one = { 0 };
            pc_gpu_gl_filter = 1;
            if (i + 1 < argc && pc_settings_set(&one, "texture_filter", argv[i + 1])) {
                pc_gpu_gl_filter = one.textureFilter;
                ++i;
            }
        } else if (strcmp(argv[i], "--anisotropy") == 0 && i + 1 < argc) {
            PcSettings one = { 0 };
            if (!pc_settings_set(&one, "anisotropy", argv[++i])) {
                fprintf(stderr, "--anisotropy: 0, 2, 4, 8 or 16\n");
                return 2;
            }
            pc_gpu_gl_aniso = one.anisotropy > 1 ? one.anisotropy : 1;
        } else if (strcmp(argv[i], "--aspect") == 0 && i + 1 < argc) {
            int aw = 0, ah = 0;
            if (sscanf(argv[++i], "%d:%d", &aw, &ah) != 2 || aw <= 0 || ah <= 0 || aw * 3 < ah * 4 || aw > ah * 4) {
                fprintf(stderr, "--aspect: W:H from 4:3 to 4:1, e.g. 16:9\n");
                return 2;
            }
            pc_aspect_w = aw;
            pc_aspect_h = ah;
        } else if (strcmp(argv[i], "--texture-dump") == 0 && i + 1 < argc) {
            pc_texpack_dirs(argv[++i], NULL);
        } else if (strcmp(argv[i], "--texture-pack") == 0 && i + 1 < argc) {
            packDir = argv[++i];
        } else if (strcmp(argv[i], "--editor") == 0) {
            pc_window_open_editor_at_start();
        } else if (strcmp(argv[i], "--window-shot") == 0 && i + 2 < argc) {
            pc_window_shot_at(atol(argv[i + 1]), argv[i + 2]);
            i += 2;
        } else if (strcmp(argv[i], "--deterministic") == 0) {
            deterministic = 1;
        } else if (strcmp(argv[i], "--fast") == 0) {
            fastMode = 1;
        } else if (strcmp(argv[i], "--qa-hp") == 0 && i + 1 < argc) {
            pc_qa_hp = atoi(argv[++i]); /* port/game/bot_state.c */
        } else if (strcmp(argv[i], "--qa-hp-room") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%d/%d", &pc_qa_hp_zone, &pc_qa_hp_room) != 2) {
                pc_qa_hp_zone = pc_qa_hp_room = -1;
            }
        } else if (strcmp(argv[i], "--qa-arts-ready") == 0) {
            pc_qa_arts_ready = 1; /* port/game/bot_state.c */
        } else if (strcmp(argv[i], "--qa-one-hit") == 0) {
            pc_qa_one_hit = 1; /* port/game/bot_state.c */
        } else if (strcmp(argv[i], "--qa-mp") == 0 && i + 1 < argc) {
            pc_qa_mp = atoi(argv[++i]); /* port/game/bot_state.c */
        } else if (strcmp(argv[i], "--qa-learn") == 0 && i + 1 < argc) {
            pc_qa_learn_parse(argv[++i]); /* port/game/bot_state.c */
        } else if (strcmp(argv[i], "--qa-dump-actions") == 0) {
            pc_qa_dump_actions = 1; /* port/game/bot_state.c */
        } else if (strcmp(argv[i], "--dump-frames") == 0 && i + 1 < argc) {
            dumpDir = argv[++i];
        } else if (strcmp(argv[i], "--memcard1") == 0 && i + 1 < argc) {
            card1 = argv[++i];
            card1Given = 1;
        } else if (strcmp(argv[i], "--memcard2") == 0 && i + 1 < argc) {
            card2 = argv[++i];
        } else if (strcmp(argv[i], "--load-state") == 0 && i + 1 < argc) {
            loadState = argv[++i];
        } else if (strcmp(argv[i], "--save-state-at") == 0 && i + 2 < argc
                   && parse_count(argv[i + 1]) > 0) {
            pc_state_save_at(parse_count(argv[i + 1]), argv[i + 2]);
            i += 2;
        } else if (strcmp(argv[i], "--load-state-at") == 0 && i + 2 < argc
                   && parse_count(argv[i + 1]) > 0) {
            pc_state_load_at(parse_count(argv[i + 1]), argv[i + 2]);
            i += 2;
        } else if (strcmp(argv[i], "--dump-vram") == 0 && i + 1 < argc) {
            vramDumpPath = argv[++i];
        } else if (strcmp(argv[i], "--dump-every") == 0 && i + 1 < argc
                   && (dumpEvery = parse_count(argv[i + 1])) > 0) {
            ++i;
        } else if (strcmp(argv[i], "--dump-from") == 0 && i + 1 < argc
                   && (dumpFrom = parse_count(argv[i + 1])) > 0) {
            ++i;
        } else if (strcmp(argv[i], "--max-frames") == 0 && i + 1 < argc
                   && (maxFrames = parse_count(argv[i + 1])) > 0) {
            ++i;
        } else {
            usage(argv[0]);
            return 2;
        }
    }
    install_crash_handler();
    pc_log("Vagrant Story PC: starting");
    discGiven = disc != NULL && *disc != '\0';
    if (!discGiven) {
        disc = settings.disc[0] != '\0' ? settings.disc : DEFAULT_DISC;
        if (headless && access(disc, R_OK) != 0 && pc_settings_load(&settings) && settings.disc[0] != '\0') {
            disc = settings.disc;
        }
    }
    discState = pc_disc_check(disc, image, sizeof image, message, sizeof message);
    if (!headless && extractPath == NULL && botStatePath == NULL) {
        const char* mark = pc_config_path("starting");
        if (useSettings && glChosen && glChosen == settings.renderer && mark != NULL && access(mark, F_OK) == 0) {
            remove(mark);
            settings.renderer = PC_RENDER_SOFTWARE;
            notice = "Last time the game stopped while it was starting, perhaps because of the graphics driver. "
                     "Software drawing is chosen here for now: it works on any computer.";
            setup = 1;
        }
        if (setup || (discState == PC_DISC_BAD && !discGiven)) {
            int r;
            if (discState != PC_DISC_BAD) {
                snprintf(settings.disc, sizeof settings.disc, "%s", image);
            } else if (settings.disc[0] != '\0' && notice == NULL) {
                notice = "The game files used until now cannot be read any more.";
            }
            for (i = 1; i < argc && notice == NULL; ++i) {
                if (strcmp(argv[i], "--gl") == 0 || strcmp(argv[i], "--vulkan") == 0 || strcmp(argv[i], "--scale") == 0
                    || strcmp(argv[i], "--aspect") == 0 || strcmp(argv[i], "--set") == 0) {
                    notice = "The game was started with options (--gl, --scale...): those win over the choices made here.";
                }
            }
            r = run_setup(&settings, notice, argv);
            if (r >= 0) {
                return r;
            }
            pc_log("no window available for the setup");
        }
    }
    if (discState == PC_DISC_BAD) {
        pc_log("%s: %s", disc, message);
        fprintf(stderr, "Choose the game files with --setup or --disc PATH.\n");
        return 1;
    }
    if (discState == PC_DISC_UNSURE) {
        pc_log("%s: %s", disc, message);
    }
    disc = image;
    if (packDir != NULL) {
        pc_texpack_dirs(NULL, packDir);
    }
    if (modDir == NULL && settings.mod[0] != '\0' && access(settings.mod, R_OK | X_OK) == 0) {
        modDir = settings.mod;
    }
    pc_disc_path = disc;
    pc_mod_dir = modDir;
    if (!pc_cd_open(disc)) {
        usage(argv[0]);
        return 1;
    }
    if (!pc_assets_load()) {
        pc_log("this does not look like an SLUS-01040 (Vagrant Story, USA) disc");
        pc_cd_close();
        return 1;
    }
    if (extractPath != NULL) {
        int ok = pc_disc_extract(extractPath, extractOut);
        pc_cd_close();
        return ok ? 0 : 2;
    }
    if (modDir != NULL && !pc_mods_open(modDir)) {
        return 2;
    }
    pc_overlay_data_init(); /* before any game code changes overlay data */
    if (dumpDir != NULL && !pc_frame_dump_init(dumpDir, (int)dumpEvery, dumpFrom)) {
        return 2;
    }
    if ((botStatePath == NULL) != (botInputPath == NULL)) {
        pc_log("--bot-state and --bot-input go together");
        return 2;
    }
    if (botStatePath != NULL) {
        /* Open order matters with FIFOs: the bot opens state for reading
         * first, then input for writing (port/tools/bot.py). */
        /* A bot that exits must detach it (EPIPE), not kill the game. */
        signal(SIGPIPE, SIG_IGN);
        botState = fopen(botStatePath, "w");
        botInput = botState != NULL ? fopen(botInputPath, "r") : NULL;
        if (botState == NULL || botInput == NULL) {
            pc_log("bot: cannot open %s / %s", botStatePath, botInputPath);
            return 2;
        }
    }
    if (deterministic) {
        if (!headless && !pc_times_on) {
            pc_log("--deterministic needs --headless (sound and window run on real time)");
            return 2;
        }
        pc_clock_set_virtual();
    }
    if (fastMode && !deterministic) {
        pc_log("--fast is a test mode: it needs --headless --deterministic");
        return 2;
    }
    if (!headless && useSettings && glChosen && glChosen == settings.renderer) {
        mark_start();
    }
    if (!headless) {
        read_program();
    }
    if (!headless && !pc_window_open()) {
        pc_log("no window available: running headless");
        headless = 1;
    }
    if (pc_hud_on && (!pc_gpu_gl_on || pc_aspect_w * 3 == pc_aspect_h * 4)) {
        pc_log("--hud-4-3 needs --gl or --vulkan and a wide --aspect: ignored");
        pc_hud_on = 0;
    }
    if (!pc_gpu_gl_on) {
        pc_steady_shown = pc_between_on = 0; /* the software picture is the PS1's */
    }
    pc_steady_on = pc_steady_shown || pc_between_on;
    if (!headless) {
        pc_audio_open(); /* silent if no sound card */
    }
    if (!card1Given && !headless) {
        card1 = default_card_path();
    }
    pc_card_init(card1 != NULL && strcmp(card1, "none") != 0 ? card1 : NULL,
        card2 != NULL && strcmp(card2, "none") != 0 ? card2 : NULL);
    if (audioDumpPath != NULL && !pc_audio_dump_open(audioDumpPath)) {
        return 2;
    }
    atexit(pc_audio_close); /* finishes the WAV file on normal exits (it is also
                             * kept valid every second in case of a crash) */
    pc_gpu_reset();
    pc_timing_set_present_hook(present_frame);
    pc_timing_set_flip_hook(flip_frame);
    if (pc_between_on) {
        pc_timing_set_blank_hook(pc_window_between);
    }
    pc_timing_init();
    update_fast_mode(); /* for the first frame */
    if (fastMode) {
        pc_log("fast mode: drawing only the frames before dumped ones");
    }

    pc_state_run(game_main, loadState); /* on the game's own stack */
    pc_log("game loop returned");
    pc_cd_close();
    return 0;
}
