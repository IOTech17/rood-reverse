/* SPU layer (port/src/spu.c). */
#pragma once

/* Delivers a pending "transfer complete" callback, if any. */
void pc_spu_poll(void);

/* The emulated 512 KiB of SPU RAM (read by the mixer). */
const unsigned char* pc_spu_ram(void);

/* Same memory, writable: used by the reverb unit for its work area. */
unsigned char* pc_spu_ram_writable(void);

/* Mixer (port/src/spu_mix.c) ------------------------------------------- */

#include <stdint.h>

/* Renders the samples due up to host time `untilNs` (CLOCK_MONOTONIC). */
void pc_spu_render_until(int64_t untilNs);

/* Applies and clears the key-on/key-off registers. */
void pc_spu_apply_keys(void);

/* Host time now (CLOCK_MONOTONIC, ns). */
int64_t pc_spu_now_ns(void);
int64_t pc_spu_made_ns(void); /* the time the sound has been made up to */

/* Both, up to now: used at poll points outside the sound tick. */
void pc_spu_latch(void);

/* SPU interrupt: armed for SPU RAM byte address `addr`, fires once. */
void pc_spu_set_irq(int enable, uint32_t addr);

/* Returns 1 (once) if the interrupt fired since the last call. */
int pc_spu_take_irq(void);

/* Current envelope level (0..0x7FFF) of a voice. */
int pc_spu_voice_level(int voice);

void pc_spu_set_noise_clock(int clock);

/* Silences every voice (SpuInit). */
void pc_spu_mix_reset(void);
