/* Host clock shared by the timing, CD, sound and event emulation.
 *
 * Real mode (default): CLOCK_MONOTONIC; waits sleep.
 * Virtual mode (--deterministic): time only moves when the game waits (a
 * wait jumps straight to its target) and by a small step at every poll, so
 * busy-wait loops still make progress. A run then depends only on its input
 * script, not on the host's speed, and runs as fast as the CPU allows. */
#pragma once
#include <stdint.h>

/* Current time in nanoseconds (arbitrary origin). */
int64_t pc_clock_ns(void);

/* Waits until pc_clock_ns() >= targetNs. */
void pc_clock_sleep_until(int64_t targetNs);

/* Waits for a short time (busy-wait back-off). */
void pc_clock_sleep_ns(int64_t ns);

/* Virtual mode: advances time by one poll step. No-op in real mode. */
void pc_clock_poll_step(void);

/* Switches to virtual time. Call before anything reads the clock. */
void pc_clock_set_virtual(void);

int pc_clock_is_virtual(void);

/* A trial run (pc_state.h) uses virtual time, from now on: it takes no real
 * time. pc_clock_trial(0) goes back. */
void pc_clock_trial(int on);

/* After a save state load: makes pc_clock_ns() continue from `ns`, the time
 * the state was saved at. */
void pc_clock_resume(int64_t ns);
