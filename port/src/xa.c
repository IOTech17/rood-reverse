/* CD-XA audio: decodes the ADPCM audio sectors of movies and queues the
 * samples for the SPU mixer, which plays them as its "CD audio" input.
 *
 * Format (psx-spx "CDROM XA Audio ADPCM Compression"): a Form 2 sector holds
 * 18 sound groups of 128 bytes after its subheader. Each group has 16 header
 * bytes then 112 data bytes. In 4-bit mode a group carries 8 sound units of
 * 28 samples; unit i uses header byte 4 + i (shift in bits 0-3, filter in
 * bits 4-5) and the low/high nibble of data byte 16 + 4 * sample + i / 2.
 * In stereo, even units are left and odd units right. The subheader's coding
 * byte gives the channel count, sample rate (37800 or 18900 Hz) and sample
 * size.
 *
 * TODO(audio): 8-bit XA (not used by this game's movies).
 */
#include "pc_platform.h"
#include "pc_xa.h"

#include <string.h>

#define SUBHEADER  16   /* offset of the subheader in a raw sector */
#define DATA       24   /* offset of the sound groups */
#define GROUPS     18
#define GROUP_SIZE 128

/* Decoded samples waiting for the mixer: a FIFO of stereo frames at the
 * source rate. 1 s of 37.8 kHz stereo. */
#define FIFO_FRAMES 37800
static int16_t fifo[FIFO_FRAMES][2];
static uint32_t fifoRead, fifoWrite, fifoCount;
static int sourceRate = 37800;

/* ADPCM history per channel; reset at each new stream. */
static int32_t hist[2][2];

static const int xaPos[4] = { 0, 60, 115, 98 };
static const int xaNeg[4] = { 0, 0, -52, -55 };

void pc_xa_reset(void)
{
    fifoRead = fifoWrite = fifoCount = 0;
    memset(hist, 0, sizeof hist);
}

static void push(int16_t l, int16_t r)
{
    if (fifoCount == FIFO_FRAMES) {
        return; /* the mixer is not keeping up: drop rather than overwrite */
    }
    fifo[fifoWrite][0] = l;
    fifo[fifoWrite][1] = r;
    fifoWrite = (fifoWrite + 1) % FIFO_FRAMES;
    ++fifoCount;
}

/* Decodes the 28 samples of sound unit `unit` of `group` into out[]. */
static void decode_unit(const uint8_t* group, int unit, int32_t* h, int16_t out[28])
{
    uint8_t header = group[4 + unit];
    int shift = header & 0x0F;
    int filter = (header >> 4) & 3;
    int i;
    if (shift > 12) shift = 9;
    for (i = 0; i < 28; ++i) {
        uint8_t byte = group[16 + i * 4 + unit / 2];
        int nib = (unit & 1) ? (byte >> 4) : (byte & 0x0F);
        int32_t s = (int32_t)(int16_t)(nib << 12) >> shift;
        s += (h[0] * xaPos[filter] + h[1] * xaNeg[filter] + 32) >> 6;
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        h[1] = h[0];
        h[0] = s;
        out[i] = (int16_t)s;
    }
}

void pc_xa_sector(const unsigned char* raw)
{
    uint8_t coding = raw[SUBHEADER + 3];
    int stereo = (coding & 3) == 1;
    int rate = ((coding >> 2) & 3) == 1 ? 18900 : 37800;
    int bits8 = ((coding >> 4) & 3) == 1;
    int g, u, i;

    if (bits8) {
        return; /* not used by the game (see TODO) */
    }
    if (rate != sourceRate) {
        sourceRate = rate;
    }
    for (g = 0; g < GROUPS; ++g) {
        const uint8_t* group = raw + DATA + g * GROUP_SIZE;
        int16_t a[28], b[28];
        if (stereo) {
            for (u = 0; u < 8; u += 2) {
                decode_unit(group, u, hist[0], a);
                decode_unit(group, u + 1, hist[1], b);
                for (i = 0; i < 28; ++i) {
                    push(a[i], b[i]);
                }
            }
        } else {
            for (u = 0; u < 8; ++u) {
                decode_unit(group, u, hist[0], a);
                for (i = 0; i < 28; ++i) {
                    push(a[i], a[i]);
                }
            }
        }
    }
}

int pc_xa_rate(void) { return sourceRate; }

/* CD-to-SPU attenuation (CdMix/DsMix): 0x80 = 100 %. Reset value: plain
 * stereo (left to left, right to right). */
static int atvLL = 0x80, atvLR = 0, atvRR = 0x80, atvRL = 0;

void pc_xa_set_mix(int leftToLeft, int leftToRight, int rightToRight, int rightToLeft)
{
    atvLL = leftToLeft & 0xFF;
    atvLR = leftToRight & 0xFF;
    atvRR = rightToRight & 0xFF;
    atvRL = rightToLeft & 0xFF;
}

static int16_t sat16(int32_t v) { return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }

int pc_xa_pop(int16_t* l, int16_t* r)
{
    int32_t inL, inR;
    if (fifoCount == 0) {
        return 0;
    }
    inL = fifo[fifoRead][0];
    inR = fifo[fifoRead][1];
    *l = sat16((inL * atvLL + inR * atvRL) >> 7);
    *r = sat16((inR * atvRR + inL * atvLR) >> 7);
    fifoRead = (fifoRead + 1) % FIFO_FRAMES;
    --fifoCount;
    return 1;
}
