/* PC entry point: PS1 memory map, overlay jumps and logging. */
#define _GNU_SOURCE
#include "pc_platform.h"
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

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

__attribute__((constructor)) static void pc_memory_init(void)
{
    map_fixed(PC_PSX_RAM_BASE, PC_PSX_RAM_SIZE, "PS1 RAM");
    map_fixed(PC_SCRATCH_BASE, PC_SCRATCH_SIZE, "scratchpad");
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

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;
    pc_log("Vagrant Story PC: starting");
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
    return 0;
}
