/* PsyQ <sys/types.h> integer types, kept at their PS1 widths.
 *
 * Shared by the game sources (through port_compat.h) and by the platform layer,
 * which includes the PsyQ headers to use the exact same structs and constants. */
#pragma once

#ifndef PSX_TYPES_DEFINED
#define PSX_TYPES_DEFINED
typedef unsigned char  u_char;
typedef unsigned short u_short;
typedef unsigned int   u_int;
typedef unsigned long  u_long; /* 32 bits in the -m32 build, like on the PS1 */
#endif
