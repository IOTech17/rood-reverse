/* Host clock: real (CLOCK_MONOTONIC) or virtual (deterministic runs).
 * See pc_clock.h. */
#define _POSIX_C_SOURCE 200809L
#include "pc_clock.h"

#include <errno.h>
#include <time.h>

/* Virtual time advanced by each poll: lets busy-wait loops (CD reads, SPU
 * transfers, stream frames) see time pass. 10 us = 1668 polls per vblank
 * before polls alone move the clock a whole frame. */
#define POLL_STEP_NS 10000

/* Virtual time starts at 1 s so that 0 never looks like "not started". */
static int64_t virtualNs = 1000000000LL;
static int isVirtual;

int64_t pc_clock_ns(void)
{
    struct timespec ts;
    if (isVirtual) {
        return virtualNs;
    }
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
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
    ts.tv_sec = (time_t)(targetNs / 1000000000LL);
    ts.tv_nsec = (long)(targetNs % 1000000000LL);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {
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
