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

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void sleep_until(int64_t targetNs)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(targetNs / 1000000000LL);
    ts.tv_nsec = (long)(targetNs % 1000000000LL);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {
    }
}

void pc_timing_init(void)
{
    bootNs = now_ns();
    lastWaitNs = bootNs;
}

void pc_timing_set_present_hook(void (*hook)(void)) { presentHook = hook; }

/* Runs the per-vblank work for every blank that has elapsed on the host clock.
 * Capped so a long stall (debugger, slow load) does not replay hundreds of
 * callbacks at once. */
void pc_timing_poll(void)
{
    static int inPoll;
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

    /* Interrupts not tied to the vblank: DMA completion and root counters.
     * Audio is rendered up to now first, with the registers as they were,
     * then callbacks run and their key-on/off writes are applied. */
    pc_spu_render_until(pc_spu_now_ns());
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

int VSync(int mode)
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

    /* mode 0: the next blank. mode n > 1: n blanks after the previous wait,
     * or the next blank if the game is already late (as on hardware). */
    {
        int64_t target = vblankCount + 1;
        if (mode > 1 && lastWaitVblank + mode > target) {
            target = lastWaitVblank + mode;
        }
        while (vblankCount < target) {
            sleep_until(bootNs + (vblankCount + 1) * NTSC_VBLANK_NS);
            pc_timing_poll();
        }
    }

    if (presentHook != NULL) {
        presentHook(); /* show the finished frame, pump window events */
    }
    lastWaitVblank = vblankCount;
    lastWaitNs = now_ns();
    return (int)hsyncs;
}

/* PsyQ returns the previous callback through the int return value. */
int VSyncCallback(void (*func)(void))
{
    void (*old)(void) = vsyncCallback;
    vsyncCallback = func;
    return (int)(intptr_t)old;
}
