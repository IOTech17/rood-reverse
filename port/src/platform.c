/* PC entry point: PS1 memory map, overlay jumps and logging. */
#define _GNU_SOURCE
#include "pc_assets.h"
#include "pc_cd.h"
#include "pc_frame_dump.h"
#include "pc_gpu.h"
#include "pc_platform.h"
#include "pc_timing.h"
#include "pc_window.h"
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
        "usage: %s [--disc PATH] [--headless] [--dump-frames DIR] [--dump-every N]\n"
        "          [--max-frames N] [--dump-vram FILE]\n"
        "  --disc PATH        raw MODE2/2352 image of your SLUS-01040 disc\n"
        "                     (default: $VS_DISC, then " DEFAULT_DISC ")\n"
        "  --headless         no window (for tests; use with --dump-frames)\n"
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
    pc_window_present();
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
    int headless = 0;
    int i;

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--disc") == 0 && i + 1 < argc) {
            disc = argv[++i];
        } else if (strcmp(argv[i], "--headless") == 0) {
            headless = 1;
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
    if (!headless && !pc_window_open()) {
        pc_log("no window available: running headless");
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
