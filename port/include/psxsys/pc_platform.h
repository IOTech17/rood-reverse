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
