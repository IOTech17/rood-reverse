/* SPU voice emulation and mixer: turns the sound chip's registers and RAM
 * into 44.1 kHz stereo samples.
 *
 * The game's sound driver (25AC.c) programs the SPU by writing its registers
 * directly (src/include/hw.h). On PC those registers are plain memory at
 * 0x1F801C00 (pc_platform.h), so writes cannot be trapped. Instead:
 *  - key-on / key-off registers are "latched" (read, applied, cleared) after
 *    every sound tick and every poll (pc_spu_apply_keys);
 *  - every other register is read when mixing.
 * Samples are rendered up to a point in time *before* the code that changes
 * the registers runs: up to each sound tick's own due time (events.c), so the
 * 240 Hz sequencer keeps its timing even though ticks are delivered in
 * bursts at 60 Hz poll points, and up to "now" at other poll points.
 *
 * The SPU interrupt (used by the game's sample streaming) fires when a voice
 * reads the block containing the IRQ address; spu.c delivers the callback.
 *
 * Implemented after the psx-spx hardware documentation ("Sound Processing
 * Unit"): ADPCM decoding with loop flags, pitch counter with FM, 4-point
 * interpolation, ADSR envelope, noise generator, per-voice and main volume,
 * reverb.
 *
 * CD audio input: XA samples decoded by xa.c, resampled from 37.8/18.9 kHz
 * to 44.1 kHz and scaled by the CD volume registers.
 *
 * Not emulated: volume sweep mode (bit 15 of a volume register; the game
 * only writes fixed volumes, see 25AC.c and SpuSetCommonMasterVolume), SPU
 * interrupts raised by reverb or CD accesses (the game's streaming IRQ is
 * on a voice address), and the hardware's 39-tap reverb resampling filter
 * (the reverb runs at 22.05 kHz with plain averaging/interpolation here).
 */
#include "pc_clock.h"
#include "pc_audio.h"
#include "pc_platform.h"
#include "pc_spu.h"
#include "pc_xa.h"

#include <math.h>
#include <string.h>
#include <time.h>

#define SAMPLE_RATE  44100
#define NUM_VOICES   24
#define SPU_RAM_MASK (512 * 1024 - 1)
#define MAX_CHUNK    2048 /* samples rendered per call at most */

/* Register block (16-bit registers), relative to 0x1F801C00. */
#define REG(off) (*(volatile uint16_t*)(uintptr_t)(PC_SPU_REGS_BASE + (off)))
#define VOICE_REG(v, off) REG((v) * 16 + (off))
#define R_VOL_L    0x00
#define R_VOL_R    0x02
#define R_PITCH    0x04
#define R_START    0x06
#define R_ADSR_LO  0x08
#define R_ADSR_HI  0x0A
#define R_ADSR_VOL 0x0C /* current envelope level, written by the SPU */
#define R_REPEAT   0x0E
#define R_MAIN_L   0x180
#define R_MAIN_R   0x182
#define R_REV_OUT_L 0x184 /* reverb output volume */
#define R_REV_OUT_R 0x186
#define R_KON_LO   0x188
#define R_KON_HI   0x18A
#define R_KOFF_LO  0x18C
#define R_KOFF_HI  0x18E
#define R_FM_LO    0x190
#define R_FM_HI    0x192
#define R_NOISE_LO 0x194
#define R_NOISE_HI 0x196
#define R_EON_LO   0x198 /* voices sent to the reverb unit */
#define R_EON_HI   0x19A
#define R_ENDX_LO  0x19C
#define R_ENDX_HI  0x19E
#define R_REV_BASE 0x1A2 /* reverb work area start, 8-byte units */
#define R_CONTROL  0x1AA
#define R_CD_VOL_L 0x1B0
#define R_CD_VOL_R 0x1B2
#define R_REV_REGS 0x1C0 /* 32 reverb parameters, see Reverb below */

#define CTRL_CD_REVERB 0x04 /* CD audio also feeds the reverb unit */
#define CTRL_REVERB    0x80 /* reverb unit writes its work area */

enum Phase { PH_OFF, PH_ATTACK, PH_DECAY, PH_SUSTAIN, PH_RELEASE };

typedef struct {
    uint32_t addr;       /* byte address of the current ADPCM block */
    uint32_t repeat;     /* loop address */
    uint16_t repeatReg;  /* last repeat register value seen */
    int      ignoreLoopFlag; /* game set the repeat address after key-on */
    uint32_t counter;    /* pitch counter: 12-bit fraction, sample index above */
    int16_t  decoded[28];
    int      blockIndex; /* next sample of decoded[] to feed the interpolator */
    int16_t  hist1, hist2;
    int16_t  recent[4];  /* last 4 samples fed to the interpolator, oldest first */
    int      phase;
    int32_t  level;      /* envelope 0..0x7FFF */
    int32_t  envWait;    /* samples left before the next envelope step */
    int16_t  out;        /* last output, before volume (drives FM) */
} Voice;

static Voice voices[NUM_VOICES];
static uint32_t endx;
static int noiseClock;
static int32_t noiseTimer;
static int16_t noiseLevel = 1;

/* CD input resampler: position between the two last XA frames, in units
 * of 1/44100 s scaled by the source rate. */
static int16_t cdPrev[2], cdCur[2];
static uint32_t cdPhase;

/* Reverb unit state (see Reverb below). */
static uint32_t revBase;    /* work area start (bytes); 0 = not set yet */
static uint32_t revCur;     /* current buffer position (bytes) */
static int32_t revInL, revInR;   /* input summed over the two 44.1 kHz samples */
static int16_t revPrev[2], revOut[2]; /* last two outputs, for interpolation */
static int revOdd;          /* 0/1: which 44.1 kHz sample of the pair */

/* 4-point interpolation weights, indexed by the top 8 bits of the pitch
 * counter's fraction: gaussWeight[i][k] multiplies recent[k] (oldest
 * first). Computed by init_gauss. */
static int16_t gaussWeight[256][4];

static int64_t startNs;
static int64_t samplesDone;
static int running;

/* SPU interrupt: fires once when a voice reads irqAddr, until re-armed. */
static int irqEnabled;
static uint32_t irqAddr;
static int irqPending;

/* ---- ADPCM ------------------------------------------------------------ */

static const int filterPos[5] = { 0, 60, 115, 98, 122 };
static const int filterNeg[5] = { 0, 0, -52, -55, -60 };

static void decode_block(Voice* v)
{
    const uint8_t* ram = pc_spu_ram();
    const uint8_t* b = ram + (v->addr & SPU_RAM_MASK & ~15u);
    if (irqEnabled && (irqAddr & ~15u) == (v->addr & SPU_RAM_MASK & ~15u)) {
        irqPending = 1;
        irqEnabled = 0; /* latched until the game re-arms it */
    }
    int shift = b[0] & 0x0F;
    int filter = (b[0] >> 4) & 7;
    int i;
    if (shift > 12) shift = 9; /* reserved values behave like 9 */
    if (filter > 4) filter = 4;
    for (i = 0; i < 28; ++i) {
        int nib = (b[2 + i / 2] >> ((i & 1) * 4)) & 0xF;
        int32_t s = (int32_t)(int16_t)(nib << 12) >> shift;
        s += (v->hist1 * filterPos[filter] + v->hist2 * filterNeg[filter] + 32) >> 6;
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        v->hist2 = v->hist1;
        v->hist1 = (int16_t)s;
        v->decoded[i] = (int16_t)s;
    }
    /* Loop start flag: remember this block as the loop address, unless the
     * game wrote the repeat register itself after key-on (the hardware then
     * keeps the written address). */
    if ((b[1] & 4) && !v->ignoreLoopFlag) {
        v->repeat = v->addr;
        /* The hardware copies the address into the repeat register; do the
         * same so a later game write of the old value is seen as a change. */
        v->repeatReg = (uint16_t)(v->addr >> 3);
        VOICE_REG(v - voices, R_REPEAT) = v->repeatReg;
    }
}

/* Moves to the next block after the last sample of the current one,
 * honouring the loop-end/repeat flags. */
static void next_block(Voice* v, int index)
{
    const uint8_t* ram = pc_spu_ram();
    uint8_t flags = ram[(v->addr & SPU_RAM_MASK & ~15u) + 1];
    if (flags & 1) { /* loop end */
        endx |= 1u << index;
        v->addr = v->repeat;
        if (!(flags & 2)) { /* no repeat: the voice is silenced */
            v->phase = PH_RELEASE;
            v->level = 0;
        }
    } else {
        v->addr = (v->addr + 16) & SPU_RAM_MASK;
    }
    decode_block(v);
}

/* ---- ADSR envelope ------------------------------------------------------ */

/* One envelope step (psx-spx "ADSR Envelope Operation"). */
static void env_step(Voice* v, int exponential, int decrease, int shift, int step)
{
    int32_t cycles, delta;
    if (v->envWait > 0) {
        --v->envWait;
        return;
    }
    cycles = 1 << (shift > 11 ? shift - 11 : 0);
    delta = step << (shift < 11 ? 11 - shift : 0);
    if (exponential && !decrease && v->level > 0x6000) {
        cycles *= 4;
    }
    if (exponential && decrease) {
        /* Arithmetic shift (rounds toward minus infinity): a division would
         * round to 0 at low levels and the envelope would never end. */
        delta = (delta * v->level) >> 15;
    }
    v->envWait = cycles - 1;
    v->level += delta;
    if (v->level < 0) v->level = 0;
    if (v->level > 0x7FFF) v->level = 0x7FFF;
}

static void envelope(Voice* v, int index)
{
    uint16_t lo = VOICE_REG(index, R_ADSR_LO);
    uint16_t hi = VOICE_REG(index, R_ADSR_HI);
    int32_t sustainLevel = ((lo & 0xF) + 1) * 0x800;

    switch (v->phase) {
    case PH_ATTACK:
        env_step(v, lo >> 15, 0, (lo >> 10) & 0x1F, 7 - ((lo >> 8) & 3));
        if (v->level >= 0x7FFF) {
            v->phase = PH_DECAY;
            v->envWait = 0;
        }
        break;
    case PH_DECAY:
        env_step(v, 1, 1, (lo >> 4) & 0xF, -8); /* decay shift 0..15 */
        if (v->level <= sustainLevel) {
            v->phase = PH_SUSTAIN;
            v->envWait = 0;
        }
        break;
    case PH_SUSTAIN: {
        int dec = (hi >> 14) & 1;
        int st = (hi >> 6) & 3;
        env_step(v, hi >> 15, dec, (hi >> 8) & 0x1F, dec ? -8 + st : 7 - st);
        break;
    }
    case PH_RELEASE:
        env_step(v, (hi >> 5) & 1, 1, hi & 0x1F, -8); /* release shift 0..31 */
        if (v->level == 0) {
            v->phase = PH_OFF;
        }
        break;
    default:
        break;
    }
}

/* ---- Noise -------------------------------------------------------------- */

static void noise_step(void)
{
    int stepv = 4 + (noiseClock & 3);
    int shift = noiseClock >> 2;
    uint16_t n = (uint16_t)noiseLevel;
    int parity = ((n >> 15) ^ (n >> 12) ^ (n >> 11) ^ (n >> 10) ^ 1) & 1;
    noiseTimer -= stepv;
    if (noiseTimer < 0) {
        noiseLevel = (int16_t)(n * 2 + parity);
        noiseTimer += 0x20000 >> shift;
        if (noiseTimer < 0) {
            noiseTimer += 0x20000 >> shift;
        }
    }
}

void pc_spu_set_noise_clock(int clock) { noiseClock = clock & 0x3F; }

/* ---- Key on/off ---------------------------------------------------------- */

static void key_on(int i)
{
    Voice* v = &voices[i];
    v->addr = ((uint32_t)VOICE_REG(i, R_START) << 3) & SPU_RAM_MASK & ~15u;
    v->repeatReg = VOICE_REG(i, R_REPEAT);
    v->repeat = ((uint32_t)v->repeatReg << 3) & SPU_RAM_MASK & ~15u;
    v->ignoreLoopFlag = 0;
    v->counter = 0;
    v->blockIndex = 0;
    v->hist1 = v->hist2 = 0;
    memset(v->recent, 0, sizeof v->recent);
    v->phase = PH_ATTACK;
    v->level = 0;
    v->envWait = 0;
    endx &= ~(1u << i);
    decode_block(v);
    /* The hardware's newest interpolator tap is the sample at the current
     * position, so the first sample plays at once (not one step late). */
    v->recent[3] = v->decoded[0];
    v->blockIndex = 1;
}

/* Applies and clears the key-on/key-off registers. */
void pc_spu_apply_keys(void)
{
    uint32_t on = REG(R_KON_LO) | ((uint32_t)REG(R_KON_HI) << 16);
    uint32_t off = REG(R_KOFF_LO) | ((uint32_t)REG(R_KOFF_HI) << 16);
    int i;
    if ((on | off) == 0) {
        return;
    }
    REG(R_KON_LO) = REG(R_KON_HI) = 0;
    REG(R_KOFF_LO) = REG(R_KOFF_HI) = 0;
    for (i = 0; i < NUM_VOICES; ++i) {
        if (off & (1u << i)) {
            voices[i].phase = voices[i].phase == PH_OFF ? PH_OFF : PH_RELEASE;
            voices[i].envWait = 0;
        }
        if (on & (1u << i)) {
            key_on(i);
        }
    }
}

static int32_t volume(uint16_t reg);
static int16_t clamp16(int32_t v);

/* ---- Interpolation ------------------------------------------------------- */

/* The SPU interpolates between ADPCM samples with a fixed 4-tap
 * Gaussian-shaped filter, which softens the sound (the "muffled" PS1
 * character). We build an equivalent kernel instead of storing the
 * hardware's ROM table: for an output position t between the 2nd and 3rd
 * of the 4 samples, each tap gets exp(-d^2 / 2 sigma^2), d being its
 * distance to t, and the 4 weights are scaled to sum to 0x7F80 like the
 * hardware's (slightly under unity). sigma = 0.57 sample keeps every weight
 * within about 1 % of full scale of the hardware's. */
static void init_gauss(void)
{
    const double sigma = 0.57;
    int i, k;
    for (i = 0; i < 256; ++i) {
        double t = 1.0 + i / 256.0; /* taps at 0..3, oldest first */
        double w[4], sum = 0.0;
        int total = 0;
        for (k = 0; k < 4; ++k) {
            double d = t - k;
            w[k] = exp(-(d * d) / (2.0 * sigma * sigma));
            sum += w[k];
        }
        for (k = 0; k < 4; ++k) {
            gaussWeight[i][k] = (int16_t)lround(w[k] / sum * 0x7F80);
            total += gaussWeight[i][k];
        }
        /* Put the rounding remainder on the biggest tap so the sum is exact. */
        gaussWeight[i][i < 128 ? 1 : 2] += (int16_t)(0x7F80 - total);
    }
}

static int32_t interpolate(const Voice* v)
{
    const int16_t* w = gaussWeight[(v->counter >> 4) & 0xFF];
    return (w[0] * v->recent[0] + w[1] * v->recent[1] + w[2] * v->recent[2]
               + w[3] * v->recent[3])
        >> 15;
}

/* ---- Reverb ----------------------------------------------------------------- */

/* The reverb unit (psx-spx "SPU Reverb Formula") runs at 22.05 kHz on a ring
 * buffer in SPU RAM: from the work area start (register 0x1A2, set by
 * SpuSetReverbModeType) to the end of RAM. Its 32 parameter registers
 * (0x1C0-0x1FE) are, in order: two all-pass delays, nine volumes, then
 * buffer offsets and the input volumes. Offsets are in 8-byte units,
 * relative to the current buffer position, which moves by one 16-bit
 * sample per step. The registers are read directly from memory, as the
 * game (or SpuSetReverbModeType) left them. */
enum {
    RV_dAPF1, RV_dAPF2, RV_vIIR, RV_vCOMB1, RV_vCOMB2, RV_vCOMB3, RV_vCOMB4,
    RV_vWALL, RV_vAPF1, RV_vAPF2, RV_mLSAME, RV_mRSAME, RV_mLCOMB1, RV_mRCOMB1,
    RV_mLCOMB2, RV_mRCOMB2, RV_dLSAME, RV_dRSAME, RV_mLDIFF, RV_mRDIFF,
    RV_mLCOMB3, RV_mRCOMB3, RV_mLCOMB4, RV_mRCOMB4, RV_dLDIFF, RV_dRDIFF,
    RV_mLAPF1, RV_mRAPF1, RV_mLAPF2, RV_mRAPF2, RV_vLIN, RV_vRIN
};

static int32_t rv_vol(int r) { return (int16_t)REG(R_REV_REGS + r * 2); }
static int32_t rv_off(int r) { return (int32_t)REG(R_REV_REGS + r * 2) * 8; }

/* Byte address of `offset` bytes from the current position, wrapped into
 * the work area. */
static uint32_t rv_addr(int32_t offset)
{
    uint32_t size = (SPU_RAM_MASK + 1) - revBase;
    int64_t rel = ((int64_t)revCur - revBase + offset) % (int64_t)size;
    if (rel < 0) {
        rel += size;
    }
    return (revBase + (uint32_t)rel) & SPU_RAM_MASK & ~1u;
}

static int32_t rv_read(int32_t offset)
{
    const uint8_t* ram = pc_spu_ram();
    uint32_t a = rv_addr(offset);
    return (int16_t)(ram[a] | (ram[a + 1] << 8));
}

static void rv_write(int32_t offset, int32_t value, int enabled)
{
    uint8_t* ram = pc_spu_ram_writable();
    uint32_t a = rv_addr(offset);
    int16_t v = clamp16(value);
    if (!enabled) {
        return; /* reverb master disabled: the buffer is not written */
    }
    ram[a] = (uint8_t)v;
    ram[a + 1] = (uint8_t)((uint16_t)v >> 8);
}

/* Fixed-point product; 64-bit because the reflection sums below can exceed
 * 16 bits before saturation (up to ~3e9 when multiplied). */
static int32_t mul15(int32_t a, int32_t b) { return (int32_t)(((int64_t)a * b) >> 15); }

/* One 22.05 kHz reverb step: inL/inR in, wet output in outL/outR. */
static void reverb_step(int32_t inL, int32_t inR, int16_t* outL, int16_t* outR)
{
    uint32_t base = ((uint32_t)REG(R_REV_BASE) << 3) & SPU_RAM_MASK;
    int on = (REG(R_CONTROL) & CTRL_REVERB) != 0;
    int32_t vIIR = rv_vol(RV_vIIR), vWALL = rv_vol(RV_vWALL);
    int32_t vAPF1 = rv_vol(RV_vAPF1), vAPF2 = rv_vol(RV_vAPF2);
    int32_t Lin, Rin, L, R, t;

    if (base != revBase) {
        revBase = base; /* new work area: restart at its beginning */
        revCur = base;
    }
    if (base == 0) {
        *outL = *outR = 0; /* never configured */
        return;
    }
    Lin = mul15(clamp16(inL), rv_vol(RV_vLIN));
    Rin = mul15(clamp16(inR), rv_vol(RV_vRIN));

    /* Same-side and cross reflections: an IIR low-pass of the input plus
     * an echo of the buffer ("wall"). The "- 2" reads the previous sample
     * of the destination line. */
    t = rv_read(rv_off(RV_mLSAME) - 2);
    rv_write(rv_off(RV_mLSAME), mul15(Lin + mul15(rv_read(rv_off(RV_dLSAME)), vWALL) - t, vIIR) + t, on);
    t = rv_read(rv_off(RV_mRSAME) - 2);
    rv_write(rv_off(RV_mRSAME), mul15(Rin + mul15(rv_read(rv_off(RV_dRSAME)), vWALL) - t, vIIR) + t, on);
    t = rv_read(rv_off(RV_mLDIFF) - 2);
    rv_write(rv_off(RV_mLDIFF), mul15(Lin + mul15(rv_read(rv_off(RV_dRDIFF)), vWALL) - t, vIIR) + t, on);
    t = rv_read(rv_off(RV_mRDIFF) - 2);
    rv_write(rv_off(RV_mRDIFF), mul15(Rin + mul15(rv_read(rv_off(RV_dLDIFF)), vWALL) - t, vIIR) + t, on);

    /* Early echo: four comb taps. */
    L = mul15(rv_vol(RV_vCOMB1), rv_read(rv_off(RV_mLCOMB1))) + mul15(rv_vol(RV_vCOMB2), rv_read(rv_off(RV_mLCOMB2)))
        + mul15(rv_vol(RV_vCOMB3), rv_read(rv_off(RV_mLCOMB3))) + mul15(rv_vol(RV_vCOMB4), rv_read(rv_off(RV_mLCOMB4)));
    R = mul15(rv_vol(RV_vCOMB1), rv_read(rv_off(RV_mRCOMB1))) + mul15(rv_vol(RV_vCOMB2), rv_read(rv_off(RV_mRCOMB2)))
        + mul15(rv_vol(RV_vCOMB3), rv_read(rv_off(RV_mRCOMB3))) + mul15(rv_vol(RV_vCOMB4), rv_read(rv_off(RV_mRCOMB4)));
    L = clamp16(L);
    R = clamp16(R);

    /* Late reverb: two all-pass filters in series per side. */
    t = rv_read(rv_off(RV_mLAPF1) - rv_off(RV_dAPF1));
    L = clamp16(L - mul15(vAPF1, t));
    rv_write(rv_off(RV_mLAPF1), L, on);
    L = clamp16(mul15(L, vAPF1) + t);
    t = rv_read(rv_off(RV_mRAPF1) - rv_off(RV_dAPF1));
    R = clamp16(R - mul15(vAPF1, t));
    rv_write(rv_off(RV_mRAPF1), R, on);
    R = clamp16(mul15(R, vAPF1) + t);

    t = rv_read(rv_off(RV_mLAPF2) - rv_off(RV_dAPF2));
    L = clamp16(L - mul15(vAPF2, t));
    rv_write(rv_off(RV_mLAPF2), L, on);
    L = clamp16(mul15(L, vAPF2) + t);
    t = rv_read(rv_off(RV_mRAPF2) - rv_off(RV_dAPF2));
    R = clamp16(R - mul15(vAPF2, t));
    rv_write(rv_off(RV_mRAPF2), R, on);
    R = clamp16(mul15(R, vAPF2) + t);

    /* The reverb output volume is a plain signed 16-bit value (not the
     * voice volume format with a sweep bit): 0x3FFF = 50 %. */
    *outL = clamp16(mul15(L, (int16_t)REG(R_REV_OUT_L)));
    *outR = clamp16(mul15(R, (int16_t)REG(R_REV_OUT_R)));

    /* Advance one sample; wrap from the end of RAM to the work area start. */
    revCur += 2;
    if (revCur > SPU_RAM_MASK) {
        revCur = revBase;
    }
}

/* ---- Mixing --------------------------------------------------------------- */

/* Fixed-mode volume register: bits 14-0 are volume/2 (signed). Sweep mode
 * (bit 15, unused by the game) is approximated by its maximum. */
static int32_t volume(uint16_t reg)
{
    if (reg & 0x8000) {
        return 0x7FFF;
    }
    return (int16_t)(reg << 1);
}

static int16_t clamp16(int32_t v) { return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }

/* Next CD audio frame at 44.1 kHz (linear interpolation of the XA input). */
static void cd_sample(int32_t* l, int32_t* r)
{
    uint32_t rate = (uint32_t)pc_xa_rate();
    cdPhase += rate;
    while (cdPhase >= SAMPLE_RATE) {
        int16_t nl, nr;
        cdPhase -= SAMPLE_RATE;
        cdPrev[0] = cdCur[0];
        cdPrev[1] = cdCur[1];
        if (pc_xa_pop(&nl, &nr)) {
            cdCur[0] = nl;
            cdCur[1] = nr;
        } else {
            cdCur[0] = cdCur[1] = 0; /* nothing queued: silence */
        }
    }
    *l = cdPrev[0] + (int32_t)(((int64_t)(cdCur[0] - cdPrev[0]) * cdPhase) / SAMPLE_RATE);
    *r = cdPrev[1] + (int32_t)(((int64_t)(cdCur[1] - cdPrev[1]) * cdPhase) / SAMPLE_RATE);
}

static void render(int16_t* out, int frames)
{
    uint32_t fm = REG(R_FM_LO) | ((uint32_t)REG(R_FM_HI) << 16);
    uint32_t noise = REG(R_NOISE_LO) | ((uint32_t)REG(R_NOISE_HI) << 16);
    uint32_t eon = REG(R_EON_LO) | ((uint32_t)REG(R_EON_HI) << 16);
    int cdReverb = (REG(R_CONTROL) & CTRL_CD_REVERB) != 0;
    int32_t mainL = volume(REG(R_MAIN_L));
    int32_t mainR = volume(REG(R_MAIN_R));
    int32_t cdVolL = (int16_t)REG(R_CD_VOL_L); /* signed, 0x7FFF = full */
    int32_t cdVolR = (int16_t)REG(R_CD_VOL_R);
    int f, i;

    for (f = 0; f < frames; ++f) {
        int32_t accL = 0, accR = 0, sendL = 0, sendR = 0;
        noise_step();
        for (i = 0; i < NUM_VOICES; ++i) {
            Voice* v = &voices[i];
            uint32_t pitch;
            int32_t s;
            if (v->phase == PH_OFF) {
                v->out = 0;
                continue;
            }
            /* A repeat address written by the game after key-on wins. */
            if (VOICE_REG(i, R_REPEAT) != v->repeatReg) {
                v->repeatReg = VOICE_REG(i, R_REPEAT);
                v->repeat = ((uint32_t)v->repeatReg << 3) & SPU_RAM_MASK & ~15u;
                v->ignoreLoopFlag = 1;
            }
            /* A repeat address written by the game after key-on also makes
             * the voice ignore later loop-start flags (decode_block). */
            s = interpolate(v);
            if (noise & (1u << i)) {
                s = noiseLevel;
            }
            envelope(v, i);
            s = (s * v->level) >> 15;
            v->out = (int16_t)s;
            {
                int32_t l = (s * volume(VOICE_REG(i, R_VOL_L))) >> 15;
                int32_t r = (s * volume(VOICE_REG(i, R_VOL_R))) >> 15;
                accL += l;
                accR += r;
                if (eon & (1u << i)) { /* this voice also feeds the reverb */
                    sendL += l;
                    sendR += r;
                }
            }
            VOICE_REG(i, R_ADSR_VOL) = (uint16_t)v->level;

            /* Advance the pitch counter (FM: modulated by the previous
             * voice's output). */
            pitch = VOICE_REG(i, R_PITCH);
            if (i > 0 && (fm & (1u << i))) {
                pitch = (uint32_t)(((int64_t)pitch * (0x8000 + voices[i - 1].out)) >> 15);
            }
            if (pitch > 0x4000) pitch = 0x4000; /* hardware limit: 4x */
            v->counter += pitch;
            while (v->counter >= 0x1000) {
                v->counter -= 0x1000;
                v->recent[0] = v->recent[1];
                v->recent[1] = v->recent[2];
                v->recent[2] = v->recent[3];
                /* Leave the block only when its next sample is needed (this
                 * is also when loop-end flags take effect). */
                if (v->blockIndex >= 28) {
                    v->blockIndex = 0;
                    next_block(v, i);
                }
                v->recent[3] = v->decoded[v->blockIndex++];
            }
        }
        {
            int32_t cdL, cdR, wetL, wetR;
            cd_sample(&cdL, &cdR);
            cdL = (cdL * cdVolL) >> 15;
            cdR = (cdR * cdVolR) >> 15;
            if (cdReverb) {
                sendL += cdL;
                sendR += cdR;
            }
            /* The reverb runs at half rate: average each pair of inputs,
             * step once per pair, and interpolate the output between the
             * last two steps. */
            revInL += clamp16(sendL);
            revInR += clamp16(sendR);
            if (revOdd) {
                revPrev[0] = revOut[0];
                revPrev[1] = revOut[1];
                reverb_step(revInL / 2, revInR / 2, &revOut[0], &revOut[1]);
                revInL = revInR = 0;
                wetL = revPrev[0];
                wetR = revPrev[1];
            } else {
                wetL = (revPrev[0] + revOut[0]) / 2;
                wetR = (revPrev[1] + revOut[1]) / 2;
            }
            revOdd ^= 1;
            /* Voices, CD and reverb are summed and saturated to 16 bits,
             * then the main volume applies to all of them, as on hardware. */
            out[f * 2] = clamp16((clamp16(accL + cdL + wetL) * mainL) >> 15);
            out[f * 2 + 1] = clamp16((clamp16(accR + cdR + wetR) * mainR) >> 15);
        }
    }
    REG(R_ENDX_LO) = (uint16_t)endx;
    REG(R_ENDX_HI) = (uint16_t)(endx >> 16);
}

/* Real or virtual time (pc_clock.h). */
static int64_t now_ns(void) { return pc_clock_ns(); }

/* Renders every sample due up to host time `untilNs` (capped at 100 ms
 * after a stall so the output does not lag behind forever). */
void pc_spu_render_until(int64_t untilNs)
{
    int16_t buf[MAX_CHUNK * 2];
    int64_t due;
    if (!running) {
        startNs = untilNs;
        samplesDone = 0;
        running = 1;
        return;
    }
    if (untilNs <= startNs) {
        return;
    }
    due = (untilNs - startNs) / 1000000000LL * SAMPLE_RATE
        + (untilNs - startNs) % 1000000000LL * SAMPLE_RATE / 1000000000LL;
    if (due - samplesDone > SAMPLE_RATE / 10) {
        samplesDone = due - SAMPLE_RATE / 10;
    }
    while (samplesDone < due) {
        int n = due - samplesDone > MAX_CHUNK ? MAX_CHUNK : (int)(due - samplesDone);
        render(buf, n);
        pc_audio_push(buf, n);
        samplesDone += n;
    }
}

void pc_spu_latch(void)
{
    pc_spu_render_until(now_ns());
    pc_spu_apply_keys();
}

int64_t pc_spu_now_ns(void) { return now_ns(); }

int64_t pc_spu_made_ns(void) { return startNs + samplesDone * 1000000000LL / SAMPLE_RATE; }

void pc_spu_set_irq(int enable, uint32_t addr)
{
    irqAddr = addr & SPU_RAM_MASK;
    irqEnabled = enable;
}

int pc_spu_take_irq(void)
{
    int pending = irqPending;
    irqPending = 0;
    return pending;
}

int pc_spu_voice_level(int voice)
{
    return (voice >= 0 && voice < NUM_VOICES) ? voices[voice].level : 0;
}

void pc_spu_mix_reset(void)
{
    memset(voices, 0, sizeof voices);
    init_gauss();
    revBase = revCur = 0;
    revInL = revInR = 0;
    revPrev[0] = revPrev[1] = revOut[0] = revOut[1] = 0;
    revOdd = 0;
    endx = 0;
    running = 0;
    irqEnabled = irqPending = 0;
}
