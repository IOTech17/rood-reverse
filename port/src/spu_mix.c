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
 * Unit"): ADPCM decoding with loop flags, pitch counter with FM, ADSR
 * envelope, noise generator, per-voice and main volume.
 *
 * CD audio input: XA samples decoded by xa.c, resampled from 37.8/18.9 kHz
 * to 44.1 kHz and scaled by the CD volume registers.
 *
 * TODO(audio): reverb, Gaussian interpolation (linear for now), volume
 * sweeps (treated as fixed volume).
 */
#include "pc_audio.h"
#include "pc_platform.h"
#include "pc_spu.h"
#include "pc_xa.h"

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
#define R_KON_LO   0x188
#define R_KON_HI   0x18A
#define R_KOFF_LO  0x18C
#define R_KOFF_HI  0x18E
#define R_FM_LO    0x190
#define R_FM_HI    0x192
#define R_NOISE_LO 0x194
#define R_NOISE_HI 0x196
#define R_ENDX_LO  0x19C
#define R_ENDX_HI  0x19E
#define R_CONTROL  0x1AA
#define R_CD_VOL_L 0x1B0
#define R_CD_VOL_R 0x1B2

enum Phase { PH_OFF, PH_ATTACK, PH_DECAY, PH_SUSTAIN, PH_RELEASE };

typedef struct {
    uint32_t addr;       /* byte address of the current ADPCM block */
    uint32_t repeat;     /* loop address */
    uint16_t repeatReg;  /* last repeat register value seen */
    uint32_t counter;    /* pitch counter: 12-bit fraction, sample index above */
    int16_t  decoded[28];
    int      blockIndex; /* decoded[] valid for the block at addr */
    int16_t  hist1, hist2;
    int16_t  prev;       /* previous output sample (interpolation) */
    int16_t  cur;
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
    /* Loop start flag: remember this block as the loop address. */
    if (b[1] & 4) {
        v->repeat = v->addr;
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
    v->counter = 0;
    v->blockIndex = 0;
    v->hist1 = v->hist2 = 0;
    v->prev = v->cur = 0;
    v->phase = PH_ATTACK;
    v->level = 0;
    v->envWait = 0;
    endx &= ~(1u << i);
    decode_block(v);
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

/* ---- Mixing --------------------------------------------------------------- */

/* Fixed-mode volume register: bits 14-0 are volume/2 (signed). Sweep mode
 * (bit 15) is approximated by its maximum. */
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
    int32_t mainL = volume(REG(R_MAIN_L));
    int32_t mainR = volume(REG(R_MAIN_R));
    int32_t cdVolL = (int16_t)REG(R_CD_VOL_L); /* signed, 0x7FFF = full */
    int32_t cdVolR = (int16_t)REG(R_CD_VOL_R);
    int f, i;

    for (f = 0; f < frames; ++f) {
        int32_t accL = 0, accR = 0;
        noise_step();
        for (i = 0; i < NUM_VOICES; ++i) {
            Voice* v = &voices[i];
            uint32_t pitch;
            int32_t s, frac;
            if (v->phase == PH_OFF) {
                v->out = 0;
                continue;
            }
            /* A repeat address written by the game after key-on wins. */
            if (VOICE_REG(i, R_REPEAT) != v->repeatReg) {
                v->repeatReg = VOICE_REG(i, R_REPEAT);
                v->repeat = ((uint32_t)v->repeatReg << 3) & SPU_RAM_MASK & ~15u;
            }
            /* Linear interpolation between the last two decoded samples. */
            frac = (int32_t)(v->counter & 0xFFF);
            s = v->prev + (((v->cur - v->prev) * frac) >> 12);
            if (noise & (1u << i)) {
                s = noiseLevel;
            }
            envelope(v, i);
            s = (s * v->level) >> 15;
            v->out = (int16_t)s;
            accL += (s * volume(VOICE_REG(i, R_VOL_L))) >> 15;
            accR += (s * volume(VOICE_REG(i, R_VOL_R))) >> 15;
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
                v->prev = v->cur;
                v->cur = v->decoded[v->blockIndex];
                if (++v->blockIndex >= 28) {
                    v->blockIndex = 0;
                    next_block(v, i);
                }
            }
        }
        {
            int32_t cdL, cdR;
            cd_sample(&cdL, &cdR);
            /* The voice sum saturates to 16 bits before the main volume, as
             * on hardware (and to keep the products inside 32 bits). */
            out[f * 2] = clamp16(((clamp16(accL) * mainL) >> 15) + ((cdL * cdVolL) >> 15));
            out[f * 2 + 1] = clamp16(((clamp16(accR) * mainR) >> 15) + ((cdR * cdVolR) >> 15));
        }
    }
    REG(R_ENDX_LO) = (uint16_t)endx;
    REG(R_ENDX_HI) = (uint16_t)(endx >> 16);
}

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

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
    endx = 0;
    running = 0;
    irqEnabled = irqPending = 0;
}
