/* PC platform layer shared declarations. */
#pragma once
#include <stdint.h>

/* PS1 address map reproduced in the 32-bit process so the game's 24-bit
 * ordering-table links and fixed addresses keep working unchanged. */
#define PC_PSX_RAM_BASE   0x80000000u
#define PC_PSX_RAM_SIZE   0x00400000u /* 2 MiB PS1 RAM + headroom */
/* Scratchpad (0x1F800000, 1 KiB) and the hardware I/O ports right after it
 * (0x1F801000-0x1F802FFF). The game writes the SPU voice registers directly
 * (src/include/hw.h); here they are plain memory that the sound emulation
 * reads, the way the chip latches the values the CPU stores. */
#define PC_SCRATCH_BASE   0x1F800000u
#define PC_SCRATCH_SIZE   0x00003000u
#define PC_SPU_REGS_BASE  0x1F801C00u /* 24 voices x 16 bytes, then globals */

/* Marks a port variable that belongs to this process, not to the emulated
 * machine: host handles (FILE*, SDL objects), heap pointers, options and
 * settings. Such variables are gathered in their own section and are never
 * written to, or overwritten by, a save state (port/src/state.c). Everything
 * else from the start of .data to the end of .bss is machine state: a new
 * variable holding a host pointer or handle must be PC_HOST. */
#define PC_HOST __attribute__((section("pc_host")))

/* The disc image the game reads and the --mod folder (NULL: none). */
extern const char* pc_disc_path;
extern const char* pc_mod_dir;

/* For port functions that can be live on the game stack while a save state
 * is written (the call chain game -> VSync -> present hook -> state.c, and
 * game_main below the game). The stack protector's canary is random per
 * process: such a frame, restored by a load into another process, would
 * fail its check on return ("stack smashing detected"). */
#define PC_NO_CANARY __attribute__((no_stack_protector))

/* Frames displayed so far (the --max-frames / --press frame number). */
long pc_frames_shown(void);

/* Creates the parent directories of path (like mkdir -p). */
void pc_make_parent_dirs(const char* path);

void pc_log(const char* fmt, ...);

/* Logs a message and exits: for conditions the port cannot recover from. */
__attribute__((noreturn)) void pc_fatal(const char* fmt, ...);
void pc_stub_hit(const char* name);
#define PC_STUB(name)                                                                    \
    do {                                                                                 \
        static int _seen;                                                                \
        if (!_seen) {                                                                    \
            _seen = 1;                                                                   \
            pc_stub_hit(name);                                                           \
        }                                                                                \
    } while (0)

#define PC_ASSET(name, size) __attribute__((aligned(4))) unsigned char name[size]
