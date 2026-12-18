/* PC entry point: PS1 memory map, overlay jumps and logging. */
#define _GNU_SOURCE
#include "pc_assets.h"
#include "pc_cd.h"
#include "pc_frame_dump.h"
#include "pc_gpu.h"
#include "pc_platform.h"
#include "pc_timing.h"
#include <execinfo.h>
#include <setjmp.h>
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

/* Overlay load addresses, as in src/SLUS_010.40/overlay.s. */
void* const vs_overlay_slots[5] = {
    (void*)0x80068800, (void*)0x800F9800, (void*)0x80102800, (void*)0x800F9800,
    (void*)0x800F9800,
};

void pc_log(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("[vs] ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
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

/* Prints the fault address and a raw backtrace (resolve the addresses with
 * addr2line -e vagrantstory). Only async-signal-safe calls are used. */
static void crash_handler(int sig, siginfo_t* info, void* ctx)
{
    static const char msg[] = "\n[vs] fatal signal, backtrace:\n";
    void* frames[64];
    char line[64];
    int n;
    (void)ctx;
    if (write(STDERR_FILENO, msg, sizeof msg - 1) < 0) {
        _exit(128 + sig);
    }
    n = snprintf(line, sizeof line, "[vs] signal %d at address %p\n", sig, info->si_addr);
    if (n > 0 && write(STDERR_FILENO, line, (size_t)n) < 0) {
        _exit(128 + sig);
    }
    n = backtrace(frames, 64);
    backtrace_symbols_fd(frames, n, STDERR_FILENO);
    _exit(128 + sig);
}

static void install_crash_handler(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
}

__attribute__((constructor)) static void pc_memory_init(void)
{
    map_fixed(PC_PSX_RAM_BASE, PC_PSX_RAM_SIZE, "PS1 RAM");
    map_fixed(PC_SCRATCH_BASE, PC_SCRATCH_SIZE, "scratchpad and I/O ports");
}

/* gcc 2.x startup hook called by vs_main_exec: nothing to do on PC. */
void __main(void) {}

/* The PS1 code saves the stack pointer once (vs_overlay_getSp) and later
 * resets it while tail-jumping to the title or battle loop. On PC we unwind
 * to main() with longjmp and call the target from there. */
static jmp_buf pc_top;
static void (*pc_next)(void);

void vs_overlay_getSp(void* save) { (void)save; }

void vs_overlay_jumpToTitle(void* save)
{
    (void)save;
    pc_next = vs_main_execTitle;
    longjmp(pc_top, 1);
}

void vs_overlay_jumpToBattle(void* save)
{
    (void)save;
    pc_next = vs_battle_exec;
    longjmp(pc_top, 1);
}

/* Busy-wait of 4096 nops on the PS1. */
void vs_overlay_wait(void) {}

/* Default disc location, relative to the working directory (the repo root
 * in development: the matching build expects the dump there too). */
#define DEFAULT_DISC "disks/SLUS-01040.bin"

static void usage(const char* argv0)
{
    fprintf(stderr,
        "usage: %s [--disc PATH] [--dump-frames DIR] [--dump-every N] [--max-frames N]\n"
        "  --disc PATH        raw MODE2/2352 image of your SLUS-01040 disc\n"
        "                     (default: $VS_DISC, then " DEFAULT_DISC ")\n"
        "  --dump-frames DIR  write displayed frames as PPM images into DIR\n"
        "  --dump-every N     only dump every N-th frame (default 1)\n"
        "  --max-frames N     exit after N displayed frames (for tests)\n"
        "  --dump-vram FILE   with --max-frames: write the VRAM as PPM on exit\n",
        argv0);
}

static long maxFrames;   /* 0 = run until the game exits */
static const char* vramDumpPath; /* --dump-vram: written when exiting */
static long framesShown;

/* Parses a positive decimal integer option value; 0 on error. */
static long parse_count(const char* s)
{
    char* end;
    long v = strtol(s, &end, 10);
    return (end != s && *end == '\0' && v > 0) ? v : 0;
}

/* Runs after every VSync wait: one displayed frame. */
static void present_frame(void)
{
    pc_frame_dump_frame();
    if (maxFrames > 0 && ++framesShown >= maxFrames) {
        pc_log("reached --max-frames %ld, exiting", maxFrames);
        if (vramDumpPath != NULL) {
            pc_vram_dump(vramDumpPath);
        }
        exit(0);
    }
}

int main(int argc, char** argv)
{
    const char* disc = getenv("VS_DISC");
    const char* dumpDir = NULL;
    long dumpEvery = 1;
    int i;

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--disc") == 0 && i + 1 < argc) {
            disc = argv[++i];
        } else if (strcmp(argv[i], "--dump-frames") == 0 && i + 1 < argc) {
            dumpDir = argv[++i];
        } else if (strcmp(argv[i], "--dump-vram") == 0 && i + 1 < argc) {
            vramDumpPath = argv[++i];
        } else if (strcmp(argv[i], "--dump-every") == 0 && i + 1 < argc
                   && (dumpEvery = parse_count(argv[i + 1])) > 0) {
            ++i;
        } else if (strcmp(argv[i], "--max-frames") == 0 && i + 1 < argc
                   && (maxFrames = parse_count(argv[i + 1])) > 0) {
            ++i;
        } else {
            usage(argv[0]);
            return 2;
        }
    }
    if (disc == NULL || *disc == '\0') {
        disc = DEFAULT_DISC;
    }

    install_crash_handler();
    pc_log("Vagrant Story PC: starting");
    if (!pc_cd_open(disc)) {
        usage(argv[0]);
        return 1;
    }
    if (!pc_assets_load()) {
        pc_log("this does not look like an SLUS-01040 (Vagrant Story, USA) disc");
        pc_cd_close();
        return 1;
    }
    if (dumpDir != NULL && !pc_frame_dump_init(dumpDir, (int)dumpEvery)) {
        return 2;
    }
    pc_gpu_reset();
    pc_timing_set_present_hook(present_frame);
    pc_timing_init();

    /* The game's entry. Later jumps between the title and battle loops come
     * back here through longjmp (see vs_overlay_jumpTo*). */
    if (setjmp(pc_top) == 0) {
        vs_main_exec();
    } else {
        for (;;) {
            void (*next)(void) = pc_next;
            if (setjmp(pc_top) == 0) {
                next();
                break;
            }
        }
    }
    pc_log("game loop returned");
    pc_cd_close();
    return 0;
}
