/* PC platform layer shared declarations. */
#pragma once
#include <stdint.h>

/* PS1 address map reproduced in the 32-bit process so the game's 24-bit
 * ordering-table links and fixed addresses keep working unchanged. */
#define PC_PSX_RAM_BASE   0x80000000u
#define PC_PSX_RAM_SIZE   0x00400000u /* 2 MiB PS1 RAM + headroom */
#define PC_SCRATCH_BASE   0x1F800000u
#define PC_SCRATCH_SIZE   0x00001000u

void pc_log(const char* fmt, ...);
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
