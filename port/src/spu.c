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
 * emulation and mixer are in spu_mix.c. Reverb functions are still no-op
 * stubs (stubs_psyq.c).
 */
#include "pc_platform.h"
#include "pc_spu.h"
#include "psx_types.h"
#include <libspu.h>

#include <string.h>

#define SPU_RAM_BYTES (512 * 1024)

static u_char spuRam[SPU_RAM_BYTES];
static u_long transferAddr;              /* byte address in SPU RAM */
static SpuTransferCallbackProc transferCallback;
static int transferPending;              /* a completion is waiting for the poll */
static uint32_t irqAddr;                 /* SpuSetIRQAddr, byte address */

const u_char* pc_spu_ram(void) { return spuRam; }

void SpuInit(void)
{
    memset(spuRam, 0, sizeof spuRam);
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
