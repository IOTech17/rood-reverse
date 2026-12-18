/* SPU (sound chip) memory and transfers: the part of PsyQ libspu the game
 * needs before any sound is played.
 *
 * The PS1 SPU has 512 KiB of its own RAM holding ADPCM samples, reverb work
 * area and streaming buffers. The game uploads data with SpuWrite (DMA) and
 * is told the transfer is over by the transfer callback. We keep a real copy
 * of SPU RAM here, so the voice/mixer emulation (TODO(audio)) can play from
 * it later, and deliver the "transfer complete" callback on the next poll,
 * outside the SpuWrite call, like the asynchronous DMA interrupt.
 *
 * The game drives the voices through the SPU registers directly; the voice
 * emulation and mixer are in spu_mix.c. The reverb and master volume
 * functions below set the same registers as libspu; the reverb unit itself
 * is emulated in spu_mix.c.
 */
#include "pc_platform.h"
#include "pc_spu.h"
#include "psx_types.h"
#include <libspu.h>

/* Reverb presets of the game's libspu (src/SLUS_010.40/libspu/S_RMP0.c,
 * S_RMP2.c): the 32 reverb registers per mode and the start of each mode's
 * work area, in 8-byte SPU RAM units. */
typedef struct {
    long mask;
    u_short regs[32]; /* 0x1F801DC0-0x1F801DFE, in register order */
} PcReverbPreset;
extern PcReverbPreset _spu_rev_param[SPU_REV_MODE_MAX];
extern long _spu_rev_startaddr[SPU_REV_MODE_MAX];

#include <string.h>

#define SPU_RAM_BYTES (512 * 1024)

static u_char spuRam[SPU_RAM_BYTES];
static u_long transferAddr;              /* byte address in SPU RAM */
static SpuTransferCallbackProc transferCallback;
static int transferPending;              /* a completion is waiting for the poll */
static uint32_t irqAddr;                 /* SpuSetIRQAddr, byte address */

static long reverbMode; /* SPU_REV_MODE_*, as last set (SpuGetReverbModeType) */

const u_char* pc_spu_ram(void) { return spuRam; }

/* The reverb unit writes its work area in SPU RAM. */
u_char* pc_spu_ram_writable(void) { return spuRam; }

void SpuInit(void)
{
    memset(spuRam, 0, sizeof spuRam);
    reverbMode = SPU_REV_MODE_OFF;
    pc_spu_mix_reset();
}

void SpuInitHot(void) {}

void SpuStart(void) {}

void SpuQuit(void) { transferPending = 0; }

long SpuSetTransferMode(long mode)
{
    (void)mode; /* DMA vs. I/O transfer: no difference on PC */
    return 0;
}

/* Addresses are byte offsets into SPU RAM (the hardware uses 8-byte units). */
u_long SpuSetTransferStartAddr(u_long addr)
{
    if (addr >= SPU_RAM_BYTES) {
        pc_log("spu: transfer address 0x%lX out of range", addr);
        return 0;
    }
    transferAddr = addr & ~7ul;
    return transferAddr;
}

SpuTransferCallbackProc SpuSetTransferCallback(SpuTransferCallbackProc func)
{
    SpuTransferCallbackProc old = transferCallback;
    transferCallback = func;
    return old;
}

/* Clamps a transfer to the end of SPU RAM. */
static u_long clamp_size(u_long size)
{
    /* Subtraction, not transferAddr + size: the sum can wrap around in 32
     * bits (sizes come from sound data on the disc). transferAddr is always
     * < SPU_RAM_BYTES (checked by SpuSetTransferStartAddr). */
    if (size > SPU_RAM_BYTES - transferAddr) {
        pc_log("spu: transfer of %lu bytes at 0x%lX truncated", size, transferAddr);
        return SPU_RAM_BYTES - transferAddr;
    }
    return size;
}

u_long SpuWrite(u_char* addr, u_long size)
{
    if (addr == NULL) {
        return 0;
    }
    size = clamp_size(size);
    memcpy(spuRam + transferAddr, addr, size);
    transferPending = 1;
    return size;
}

u_long SpuRead(u_char* addr, u_long size)
{
    if (addr == NULL) {
        return 0;
    }
    size = clamp_size(size);
    memcpy(addr, spuRam + transferAddr, size);
    transferPending = 1;
    return size;
}

/* flag 0: return status; flag 1: wait for completion. Ours are instant. */
long SpuIsTransferCompleted(long flag)
{
    /* Only reports: completion callbacks are delivered by pc_spu_poll from
     * the timing layer, never from inside a library call. */
    (void)flag;
    return !transferPending;
}

static SpuIRQCallbackProc irqCallback;

long SpuSetIRQ(long mode)
{
    if (mode == SPU_OFF) {
        pc_spu_set_irq(0, irqAddr);
    } else if (mode == SPU_ON || mode == SPU_RESET) {
        pc_spu_set_irq(1, irqAddr); /* RESET: acknowledge and re-arm */
    }
    return mode;
}

/* Byte address in SPU RAM (the hardware register holds address / 8). */
u_long SpuSetIRQAddr(u_long addr)
{
    irqAddr = (uint32_t)(addr & (SPU_RAM_BYTES - 1) & ~7ul);
    return irqAddr;
}

SpuIRQCallbackProc SpuSetIRQCallback(SpuIRQCallbackProc func)
{
    SpuIRQCallbackProc old = irqCallback;
    irqCallback = func;
    return old;
}

void pc_spu_poll(void)
{
    /* SPU interrupt (sample streaming: a voice reached the IRQ address). */
    if (pc_spu_take_irq() && irqCallback != NULL) {
        irqCallback();
    }
    /* Cleared first: the callback may start the next transfer (streaming). */
    if (transferPending) {
        SpuTransferCallbackProc cb = transferCallback;
        transferPending = 0;
        if (cb != NULL) {
            cb();
        }
    }
}

long SpuSetNoiseClock(long clock)
{
    pc_spu_set_noise_clock((int)clock);
    return clock;
}

void SpuGetVoiceEnvelope(int voice, short* envx)
{
    if (envx != NULL) {
        *envx = (short)pc_spu_voice_level(voice);
    }
}

/* ---- Reverb and master volume ----------------------------------------- */

/* SPU registers used here, relative to 0x1F801C00. */
#define SPU_REG(off) (*(volatile u_short*)(uintptr_t)(PC_SPU_REGS_BASE + (off)))
#define R_MAIN_VOL_L  0x180
#define R_MAIN_VOL_R  0x182
#define R_REV_VOL_L   0x184 /* reverb output volume ("depth") */
#define R_REV_VOL_R   0x186
#define R_REV_BASE    0x1A2 /* work area start, 8-byte units */
#define R_CONTROL     0x1AA /* bit 7: reverb master enable */
#define R_REV_PARAMS  0x1C0 /* 32 reverb registers */
#define CTRL_REVERB   0x80

/* SpuSetReverb: turns the reverb unit on or off (control bit 7). libspu
 * refuses SPU_ON when the work area overlaps SpuMalloc'd memory; the game
 * does not use SpuMalloc (SpuInitMalloc is a no-op here), so it never does. */
long SpuSetReverb(long onOff)
{
    if (onOff == SPU_ON) {
        SPU_REG(R_CONTROL) |= CTRL_REVERB;
        return SPU_ON;
    }
    if (onOff == SPU_OFF) {
        SPU_REG(R_CONTROL) &= (u_short)~CTRL_REVERB;
    }
    return (SPU_REG(R_CONTROL) & CTRL_REVERB) ? SPU_ON : SPU_OFF;
}

/* SpuSetReverbModeType: loads a reverb preset, like libspu (S_SRMT.c): the
 * unit is paused while the registers change, the output depth is reset to
 * 0, and with SPU_REV_MODE_CLEAR_WA the work area (from the mode's start
 * address to the end of SPU RAM) is zeroed. */
long SpuSetReverbModeType(long mode)
{
    int clear = (mode & SPU_REV_MODE_CLEAR_WA) != 0;
    int wasOn, i;
    u_long start;

    mode &= ~SPU_REV_MODE_CLEAR_WA;
    if (mode < 0 || mode >= SPU_REV_MODE_MAX) {
        return SPU_ERROR;
    }
    reverbMode = mode;
    start = (u_long)_spu_rev_startaddr[mode] & 0xFFFF;

    wasOn = (SPU_REG(R_CONTROL) & CTRL_REVERB) != 0;
    SPU_REG(R_CONTROL) &= (u_short)~CTRL_REVERB;
    SPU_REG(R_REV_VOL_L) = 0;
    SPU_REG(R_REV_VOL_R) = 0;
    for (i = 0; i < 32; ++i) {
        SPU_REG(R_REV_PARAMS + i * 2) = _spu_rev_param[mode].regs[i];
    }
    if (clear) {
        /* Mode OFF clears only the last 0x80 bytes, as libspu does
         * (S_CRWA.c: 0x10 units of 8 bytes from 0xFFF0). */
        u_long from = mode == SPU_REV_MODE_OFF ? SPU_RAM_BYTES - 0x80 : start * 8;
        if (from < SPU_RAM_BYTES) {
            memset(spuRam + from, 0, SPU_RAM_BYTES - from);
        }
    }
    SPU_REG(R_REV_BASE) = (u_short)start;
    if (wasOn) {
        SPU_REG(R_CONTROL) |= CTRL_REVERB;
    }
    return SPU_SUCCESS;
}

void SpuGetReverbModeType(long* mode)
{
    if (mode != NULL) {
        *mode = reverbMode;
    }
}

/* Reverb output volume, signed, 0x7FFF = 100 %. */
void SpuSetReverbModeDepth(short left, short right)
{
    SPU_REG(R_REV_VOL_L) = (u_short)left;
    SPU_REG(R_REV_VOL_R) = (u_short)right;
}

/* Main volume, fixed mode (bit 15 clear), like libspu. */
void SpuSetCommonMasterVolume(short left, short right)
{
    SPU_REG(R_MAIN_VOL_L) = (u_short)(left & 0x7FFF);
    SPU_REG(R_MAIN_VOL_R) = (u_short)(right & 0x7FFF);
}
