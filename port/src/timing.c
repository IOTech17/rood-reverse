/* Video timing: PsyQ VSync/VSyncCallback on top of the host clock.
 *
 * The game paces itself with VSync(): VSync(0) waits for the next vertical
 * blank, VSync(n) waits until n blanks have passed since the previous wait,
 * VSync(1) returns horizontal blanks elapsed since the previous wait, and
 * VSync(-1) returns the total number of vertical blanks since boot.
 *
 * We emulate an NTSC display: 59.94 vblanks per second, 263 scanlines each.
 * Everything that the PS1 did from the vblank interrupt (the VSyncCallback,
 * CD interrupts) runs here, once per elapsed blank, on the game thread.
 */
#define _POSIX_C_SOURCE 200809L
#include "pc_clock.h"
#include "pc_cd.h"
#include "pc_events.h"
#include "pc_gpu.h"
#include "pc_pad.h"
#include "pc_platform.h"
#include "pc_spu.h"
#include "pc_timing.h"

#include <errno.h>
#include <time.h>

#define NTSC_VBLANK_NS 16683350LL /* 1 / 59.94 Hz */
#define NTSC_LINES     263

static int64_t bootNs;        /* host time at the first call */
static int64_t vblankCount;   /* vblanks already processed */
static int64_t lastWaitVblank;/* vblank index of the previous VSync wait */
static int64_t lastWaitNs;    /* host time of the previous VSync wait */
static void (*vsyncCallback)(void);
static void (*presentHook)(void);
static void (*flipHook)(void);
static int flipNext, flipDue;  /* the next VSync has a flip after it; not come yet */
static PC_HOST void (*blankHook)(void); /* an option: not of a save state */

/* Real or virtual time (pc_clock.h). */
static int64_t now_ns(void) { return pc_clock_ns(); }

static void sleep_until(int64_t targetNs) { pc_clock_sleep_until(targetNs); }

void pc_timing_init(void)
{
    bootNs = now_ns();
    lastWaitNs = bootNs;
}

void pc_timing_set_present_hook(void (*hook)(void)) { presentHook = hook; }
void pc_timing_set_flip_hook(void (*hook)(void)) { flipHook = hook; }
void pc_timing_flip_follows(void) { flipNext = 1; }
int pc_timing_flip_due(void) { return flipDue; }

PC_NO_CANARY void pc_timing_flip(void)
{
    if (flipDue) {
        flipDue = 0;
        flipHook();
        lastWaitNs = now_ns(); /* showing it is not the game's time */
    }
}

void pc_timing_set_blank_hook(void (*hook)(void)) { blankHook = hook; }

static int inPoll;

/* Sound up to now, or to the sound driver's first tick not run yet: what it
 * plays must start at the tick's own time, not at that of this call. */
static void make_sound(void)
{
    int64_t now = pc_spu_now_ns(), tick = pc_events_next_ns();
    pc_spu_render_until(tick < now ? tick : now);
}

void pc_timing_wait_poll(void)
{
    if (!inPoll) {
        inPoll = 1;
        make_sound();
        pc_spu_apply_keys();
        pc_events_poll();
        make_sound();
        inPoll = 0;
    }
}

/* Runs the per-vblank work for every blank that has elapsed on the host clock.
 * Capped so a long stall (debugger, slow load) does not replay hundreds of
 * callbacks at once. */
void pc_timing_poll(void)
{
    int64_t due = (now_ns() - bootNs) / NTSC_VBLANK_NS;
    int burst = 0;

    /* Called from inside a delivered callback (e.g. the sound tick waiting
     * for an SPU transfer): only complete the DMA. On the PS1 interrupts are
     * masked inside handlers, so nothing else may run nested here. */
    if (inPoll) {
        pc_spu_poll();
        pc_spu_apply_keys(); /* a stream callback may have keyed a voice */
        return;
    }
    inPoll = 1;
    pc_clock_poll_step(); /* deterministic runs: busy-wait loops see time pass */

    /* Interrupts not tied to the vblank: DMA completion and root counters.
     * Audio is rendered first, with the registers as they were,
     * then callbacks run and their key-on/off writes are applied. */
    make_sound();
    pc_spu_poll();
    pc_spu_apply_keys();
    pc_events_poll();
    pc_gpu_poll_callbacks();

    if (due - vblankCount > 8) {
        vblankCount = due - 8;
    }
    while (vblankCount < due && burst++ < 8) {
        ++vblankCount;
        pc_cd_pump();
        pc_pad_poll();
        if (vsyncCallback != NULL) {
            vsyncCallback();
        }
    }
    inPoll = 0;
}

PC_NO_CANARY int VSync(int mode)
{
    int64_t hsyncs;

    if (bootNs == 0) {
        pc_timing_init();
    }
    pc_timing_poll();

    if (mode < 0) {
        return (int)vblankCount;
    }

    hsyncs = (now_ns() - lastWaitNs) * NTSC_LINES / NTSC_VBLANK_NS;
    if (mode == 1) {
        return (int)hsyncs;
    }

    pc_timing_flip(); /* none came: shown as it is */

    /* mode 0: the next blank. mode n > 1: n blanks after the previous wait,
     * or the next blank if the game is already late (as on hardware). */
    {
        int64_t target = vblankCount + 1;
        if (mode > 1 && lastWaitVblank + mode > target) {
            target = lastWaitVblank + mode;
        }
        /* A blank just missed (4 ms): still worth a picture in the middle. */
        if (blankHook != NULL && vblankCount > lastWaitVblank && vblankCount < target
            && now_ns() - (bootNs + vblankCount * NTSC_VBLANK_NS) < 4000000) {
            blankHook();
        }
        while (vblankCount < target) {
            sleep_until(bootNs + (vblankCount + 1) * NTSC_VBLANK_NS);
            pc_timing_poll();
            if (blankHook != NULL && vblankCount < target) {
                blankHook();
            }
        }
    }

    flipDue = flipNext && flipHook != NULL;
    flipNext = 0;
    if (presentHook != NULL) {
        presentHook(); /* show the finished frame, pump window events */
    }
    lastWaitVblank = vblankCount;
    lastWaitNs = now_ns();
    return (int)hsyncs;
}

/* PsyQ returns the previous callback through the int return value. */
long pc_timing_blanks(void) { return (long)vblankCount; }

int VSyncCallback(void (*func)(void))
{
    void (*old)(void) = vsyncCallback;
    vsyncCallback = func;
    return (int)(intptr_t)old;
}
