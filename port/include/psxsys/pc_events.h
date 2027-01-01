/* Kernel events and root counters (port/src/events.c). */
#pragma once

#include <stdint.h>

/* Runs the handlers of enabled events whose root counter has fired since the
 * last call (the sound sequencer tick). Not re-entrant: nested calls return. */
void pc_events_poll(void);
/* When the first interrupt that is due or to come was due, or INT64_MAX. */
int64_t pc_events_next_ns(void);

/* Marks the enabled polled events matching (desc, spec) as pending, for
 * TestEvent. Used by the memory card layer. */
void pc_events_deliver(unsigned long desc, long spec);
