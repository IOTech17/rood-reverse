/* Kernel events, root counters and critical sections (PsyQ libapi subset).
 *
 * Two kinds of events are used by the game:
 *  - interrupt events with a handler (EvMdINTR), called when their source
 *    fires; and
 *  - polled events without handler (EvMdNOINTR), e.g. the memory card's
 *    "I/O done" / "error" / "timeout" / "new card": the source marks them
 *    pending (pc_events_deliver) and the game consumes them with TestEvent.
 *
 * The game uses a single interrupt event: root counter 2 set to fire every
 * 0x44E8 ticks of the system clock / 8 (33.8688 MHz / 8 / 17640 = 240 Hz),
 * with Sound_MainLoop as handler. That is the sound sequencer's tick.
 *
 * We emulate the counter on the host clock and run the handlers from
 * pc_events_poll(), called by the timing layer on the game thread. As on the
 * PS1 the handler interrupts whatever the game was doing at a poll point, so
 * it must not be called re-entrantly: a guard prevents that.
 */
#define _POSIX_C_SOURCE 200809L
#include "pc_clock.h"
#include "pc_events.h"
#include "pc_platform.h"
#include "pc_spu.h"
#include "pc_times.h"
#include "psx_types.h"
#include <kernel.h>
#include <libapi.h>

#include <time.h>

#define SYSCLOCK_HZ   33868800LL
#define MAX_EVENTS    16 /* the memory card code alone opens 8 */
#define COUNTER_COUNT 3

typedef long (*EventHandler)(void);

static struct {
    int           used;
    int           enabled;
    unsigned long desc;    /* source, e.g. RCntCNT2 or SwCARD */
    long          spec;    /* cause, e.g. EvSpINT or EvSpIOE */
    int           pending; /* delivered and not yet consumed by TestEvent */
    EventHandler  handler; /* NULL for polled events */
} events[MAX_EVENTS];

static struct {
    unsigned short target; /* reload value: fires when the count reaches it */
    int            running;
    int64_t        startNs;
    int64_t        fired;  /* interrupts already delivered */
} counters[COUNTER_COUNT];

static int inHandler;

/* Real or virtual time (pc_clock.h). */
static int64_t now_ns(void) { return pc_clock_ns(); }

/* Counter 2 counts at system clock / 8 (the only one the game uses). */
static int64_t counter_ticks(int i)
{
    int64_t elapsed = now_ns() - counters[i].startNs;
    /* Whole seconds and the remainder separately: elapsed * rate would
     * overflow int64 after about 36 minutes. */
    return (elapsed / 1000000000LL) * (SYSCLOCK_HZ / 8)
        + (elapsed % 1000000000LL) * (SYSCLOCK_HZ / 8) / 1000000000LL;
}

/* Host time at which interrupt number `n` of counter `i` was due. */
static int64_t tick_time_ns(int i, int64_t n)
{
    int64_t ticks = n * counters[i].target;
    const int64_t rate = SYSCLOCK_HZ / 8;
    return counters[i].startNs + ticks / rate * 1000000000LL
        + ticks % rate * 1000000000LL / rate;
}

static int counter_index(unsigned long spec)
{
    int i = (int)(spec & 0xF);
    return (spec & 0xFFFFFF00ul) == DescRC && i < COUNTER_COUNT ? i : -1;
}

long SetRCnt(unsigned long spec, unsigned short target, long mode)
{
    int i = counter_index(spec);
    (void)mode;
    if (i < 0 || target == 0) {
        return 0;
    }
    counters[i].target = target;
    return 1;
}

long StartRCnt(unsigned long spec)
{
    int i = counter_index(spec);
    if (i < 0) {
        return 0;
    }
    counters[i].running = 1;
    counters[i].startNs = now_ns();
    counters[i].fired = 0;
    return 1;
}

long StopRCnt(unsigned long spec)
{
    int i = counter_index(spec);
    if (i < 0) {
        return 0;
    }
    counters[i].running = 0;
    return 1;
}

/* Current count, wrapping at the target like the hardware in reset mode. */
long GetRCnt(unsigned long spec)
{
    int i = counter_index(spec);
    if (i < 0 || !counters[i].running || counters[i].target == 0) {
        return 0;
    }
    return (long)(counter_ticks(i) % counters[i].target);
}

long OpenEvent(unsigned long desc, long spec, long mode, long (*func)())
{
    int i;
    (void)mode; /* a handler is what makes an event an interrupt event */
    for (i = 0; i < MAX_EVENTS; ++i) {
        if (!events[i].used) {
            events[i].used = 1;
            events[i].enabled = 0;
            events[i].pending = 0;
            events[i].desc = desc;
            events[i].spec = spec;
            events[i].handler = (EventHandler)func;
            return 0xF1000000 | i; /* PsyQ-style event descriptor */
        }
    }
    pc_log("events: no free event slot");
    return -1;
}

static int event_index(long ev)
{
    int i = (int)(ev & 0xFFFF);
    return (ev & 0xFF000000) == 0xF1000000 && i < MAX_EVENTS && events[i].used ? i : -1;
}

long EnableEvent(long ev)
{
    int i = event_index(ev);
    if (i < 0) {
        return 0;
    }
    events[i].enabled = 1;
    return 1;
}

long DisableEvent(long ev)
{
    int i = event_index(ev);
    if (i < 0) {
        return 0;
    }
    events[i].enabled = 0;
    return 1;
}

long CloseEvent(long ev)
{
    int i = event_index(ev);
    if (i < 0) {
        return 0;
    }
    events[i].used = 0;
    events[i].enabled = 0;
    return 1;
}

/* Returns 1 once per delivery of a polled event, then clears it. */
long TestEvent(long ev)
{
    int i = event_index(ev);
    if (i < 0 || !events[i].pending) {
        return 0;
    }
    events[i].pending = 0;
    return 1;
}

void pc_events_deliver(unsigned long desc, long spec)
{
    int i;
    for (i = 0; i < MAX_EVENTS; ++i) {
        if (events[i].used && events[i].enabled && events[i].desc == desc
            && events[i].spec == spec) {
            events[i].pending = 1;
        }
    }
}

void UnDeliverEvent(unsigned long desc, unsigned long spec)
{
    int i;
    for (i = 0; i < MAX_EVENTS; ++i) {
        if (events[i].used && events[i].desc == desc && events[i].spec == (long)spec) {
            events[i].pending = 0;
        }
    }
}

/* Interrupts are only delivered at poll points, so these have nothing to do. */
int EnterCriticalSection(void) { return 1; }

void ExitCriticalSection(void) {}

int64_t pc_events_next_ns(void)
{
    int64_t next = INT64_MAX;
    for (int e = 0; e < MAX_EVENTS; ++e) {
        int c = events[e].used && events[e].enabled && events[e].handler != NULL ? counter_index(events[e].desc) : -1;
        if (c >= 0 && counters[c].running && counters[c].target != 0) {
            int64_t t = tick_time_ns(c, counters[c].fired + 1);
            next = t < next ? t : next;
        }
    }
    return next;
}

void pc_events_poll(void)
{
    int c, e;

    if (inHandler) {
        return;
    }
    inHandler = 1;
    for (c = 0; c < COUNTER_COUNT; ++c) {
        int64_t due;
        int burst = 0;
        if (!counters[c].running || counters[c].target == 0) {
            continue;
        }
        due = counter_ticks(c) / counters[c].target;
        /* After a stall, skip ahead instead of replaying every tick. */
        if (due - counters[c].fired > 16) {
            counters[c].fired = due - 16;
        }
        while (counters[c].fired < due && burst++ < 16) {
            ++counters[c].fired;
            for (e = 0; e < MAX_EVENTS; ++e) {
                if (events[e].used && events[e].enabled && events[e].handler != NULL
                    && counter_index(events[e].desc) == c) {
                    /* The sound tick: render audio up to the moment this
                     * tick was due (ticks arrive in bursts at poll points),
                     * run it, then apply its key-on/off writes before the
                     * next tick can overwrite them. */
                    pc_spu_render_until(tick_time_ns(c, counters[c].fired));
                    pc_times_tick(pc_spu_made_ns() - tick_time_ns(c, counters[c].fired));
                    events[e].handler();
                    pc_spu_apply_keys();
                }
            }
        }
    }
    inHandler = 0;
}
