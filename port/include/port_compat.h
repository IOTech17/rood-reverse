/* Force-included in every native (PC) compile of the game sources. */
#pragma once
#include <stdint.h>

/* PsyQ <sys/types.h> integer types, kept at their PS1 widths. */
typedef unsigned char  u_char;
typedef unsigned short u_short;
typedef unsigned int   u_int;
typedef unsigned long  u_long; /* 32-bit only on -m32; revisited for the 64-bit build */
