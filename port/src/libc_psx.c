/* PS1 C library functions whose host equivalents behave differently. */
#include <stdint.h>

/* PsyQ rand(): linear congruential generator returning 15 bits (0..0x7FFF),
 * the classic ANSI C example generator. */
static uint32_t randState = 1;

int psx_rand(void)
{
    randState = randState * 1103515245u + 12345u;
    return (int)((randState >> 16) & 0x7FFF);
}

void psx_srand(unsigned int seed) { randState = seed; }
