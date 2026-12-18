/* Kernel events and root counters (port/src/events.c). */
#pragma once

/* Runs the handlers of enabled events whose root counter has fired since the
 * last call (the sound sequencer tick). Not re-entrant: nested calls return. */
void pc_events_poll(void);

/* Marks the enabled polled events matching (desc, spec) as pending, for
 * TestEvent. Used by the memory card layer. */
void pc_events_deliver(unsigned long desc, long spec);
