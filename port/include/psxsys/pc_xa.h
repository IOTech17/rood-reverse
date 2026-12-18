/* CD-XA audio decoding (port/src/xa.c). */
#pragma once
#include <stdint.h>

/* Empties the queue and the decoder history (start of a stream). */
void pc_xa_reset(void);

/* Decodes one raw 2352-byte XA audio sector into the queue. */
void pc_xa_sector(const unsigned char* raw);

/* Sample rate of the queued audio (37800 or 18900 Hz). */
int pc_xa_rate(void);

/* Takes the oldest queued stereo frame. Returns 0 if the queue is empty. */
int pc_xa_pop(int16_t* l, int16_t* r);

/* CD audio attenuation matrix set by CdMix/DsMix: each value is a volume
 * from 0 to 0xFF, 0x80 = 100 %. Applied to the samples pc_xa_pop returns. */
void pc_xa_set_mix(int leftToLeft, int leftToRight, int rightToRight, int rightToLeft);
