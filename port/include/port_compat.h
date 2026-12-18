/* Force-included in every native (PC) compile of the game sources. */
#pragma once
#include <stdint.h>

/* PsyQ <sys/types.h> integer types, kept at their PS1 widths. */
typedef unsigned char  u_char;
typedef unsigned short u_short;
typedef unsigned int   u_int;
typedef unsigned long  u_long; /* 32-bit only on -m32; revisited for the 64-bit build */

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
