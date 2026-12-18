/* SPU layer (port/src/spu.c). */
#pragma once

/* Delivers a pending "transfer complete" callback, if any. */
void pc_spu_poll(void);

/* The emulated 512 KiB of SPU RAM (read by the mixer). */
const unsigned char* pc_spu_ram(void);

/* Mixer (port/src/spu_mix.c) ------------------------------------------- */

/* Renders the samples due on the host clock, then applies and clears the
 * key-on/key-off registers. Called after every sound tick and every poll. */
void pc_spu_latch(void);

/* Current envelope level (0..0x7FFF) of a voice. */
int pc_spu_voice_level(int voice);

void pc_spu_set_noise_clock(int clock);

/* Silences every voice (SpuInit). */
void pc_spu_mix_reset(void);
