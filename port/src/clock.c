/* Host clock: real (CLOCK_MONOTONIC) or virtual (deterministic runs).
 * See pc_clock.h. */
#define _POSIX_C_SOURCE 200809L
#include "pc_clock.h"
#include "pc_platform.h"
#include "pc_times.h"
#include "pc_timing.h"

#include <errno.h>
#include <time.h>

/* Virtual time advanced by each poll: lets busy-wait loops (CD reads, SPU
 * transfers, stream frames) see time pass. 10 us = 1668 polls per vblank
 * before polls alone move the clock a whole frame. */
#define POLL_STEP_NS 10000
#define SOUND_STEP_NS 8000000 /* real time: the sound goes on this often while waiting */

/* Virtual time starts at 1 s so that 0 never looks like "not started". */
static int64_t virtualNs = 1000000000LL;
static PC_HOST int isVirtual;
/* Real mode: subtracted from CLOCK_MONOTONIC so that time continues from a
 * loaded save state's time (pc_clock_resume). */
static PC_HOST int64_t realOffsetNs;

static int64_t monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

int64_t pc_clock_ns(void)
{
    if (isVirtual) {
        return virtualNs;
    }
    return monotonic_ns() - realOffsetNs;
}

void pc_clock_resume(int64_t ns)
{
    if (isVirtual) {
        virtualNs = ns;
    } else {
        realOffsetNs = monotonic_ns() - ns;
    }
}

void pc_clock_sleep_until(int64_t targetNs)
{
    struct timespec ts;
    if (isVirtual) {
        if (targetNs > virtualNs) {
            virtualNs = targetNs;
        }
        return;
    }
    targetNs += realOffsetNs; /* back to CLOCK_MONOTONIC */
    int64_t from = pc_times_on ? monotonic_ns() : 0;
    for (;;) {
        static PC_HOST int64_t soundAt;
        int64_t now = monotonic_ns(), to;
        if (now - soundAt >= SOUND_STEP_NS) {
            soundAt = now;
            pc_timing_wait_poll();
        }
        if (now >= targetNs) {
            break;
        }
        to = soundAt + SOUND_STEP_NS < targetNs ? soundAt + SOUND_STEP_NS : targetNs;
        ts.tv_sec = (time_t)(to / 1000000000LL);
        ts.tv_nsec = (long)(to % 1000000000LL);
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
    }
    if (pc_times_on) {
        pc_times_waited += monotonic_ns() - from;
    }
}

void pc_clock_sleep_ns(int64_t ns)
{
    pc_clock_sleep_until(pc_clock_ns() + ns);
}

void pc_clock_poll_step(void)
{
    if (isVirtual) {
        virtualNs += POLL_STEP_NS;
    }
}

void pc_clock_set_virtual(void) { isVirtual = 1; }

int pc_clock_is_virtual(void) { return isVirtual; }

void pc_clock_trial(int on)
{
    static PC_HOST int was;
    if (on) {
        was = isVirtual;
        virtualNs = pc_clock_ns();
        isVirtual = 1;
    } else {
        isVirtual = was;
    }
}
