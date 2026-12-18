/* SPU layer (port/src/spu.c). */
#pragma once

/* Delivers a pending "transfer complete" callback, if any. */
void pc_spu_poll(void);

/* The emulated 512 KiB of SPU RAM, for the future mixer. */
const unsigned char* pc_spu_ram(void);
