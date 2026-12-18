/* Force-included in every native (PC) compile of the game sources. */
#pragma once
#include <stdint.h>

#include "psx_types.h"

/* PsyQ BIOS file API (memory card): renamed so it never binds to the host libc. */
#define open      psx_open
#define close     psx_close
#define lseek     psx_lseek
#define read      psx_read
#define write     psx_write
#define ioctl     psx_ioctl
#define firstfile psx_firstfile
#define nextfile  psx_nextfile
#define erase     psx_erase
#define undelete  psx_undelete
#define format    psx_format
#define rename    psx_rename
#define cd        psx_cd

/* PsyQ libc rand()/srand(): values 0..0x7FFF (RAND_MAX of the PS1). The host
 * rand() returns up to 2^31-1, which overflows tables the game indexes with
 * it (vs_main_getRand). See port/src/libc_psx.c. */
#define rand  psx_rand
#define srand psx_srand
int  psx_rand(void);
void psx_srand(unsigned int seed);
