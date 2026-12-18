/* Memory card (PsyQ libcard and the BIOS "bu" file device).
 *
 * TODO(saves): emulate a card in slot 1 as files in a save directory. Until
 * then both slots report "no card": each card command completes with the
 * EvSpTIMOUT event on the software card descriptor, which is exactly what the
 * PS1 BIOS reports for an empty slot, and the game's menus handle it (the
 * title screen offers New Game only, saving shows "no memory card").
 */
#include "pc_events.h"
#include "pc_platform.h"
#include "psx_types.h"
#include <kernel.h>
#include <libapi.h>
#include <stddef.h>

static void report_no_card(void) { pc_events_deliver(SwCARD, EvSpTIMOUT); }

void InitCARD(long val) { (void)val; }

long StartCARD(void) { return 1; }

void _bu_init(void) {}

/* Each returns 1 (command accepted); the result arrives as an event. */
long _card_info(long chan)
{
    (void)chan;
    report_no_card();
    return 1;
}

long _card_clear(long chan)
{
    (void)chan;
    report_no_card();
    return 1;
}

long _card_load(long chan)
{
    (void)chan;
    report_no_card();
    return 1;
}

long _card_format(long chan)
{
    (void)chan;
    report_no_card();
    return 1;
}

/* BIOS file API on "buXY:" devices (renamed psx_* in the PC build, see
 * port_compat.h). With no card, every operation fails like on hardware. */
long psx_open(char* name, unsigned long mode)
{
    (void)name;
    (void)mode;
    return -1;
}

long psx_close(long fd)
{
    (void)fd;
    return -1;
}

long psx_read(long fd, void* buf, long n)
{
    (void)fd;
    (void)buf;
    (void)n;
    return -1;
}

long psx_write(long fd, void* buf, long n)
{
    (void)fd;
    (void)buf;
    (void)n;
    return -1;
}

long psx_erase(char* name)
{
    (void)name;
    return 0;
}

long psx_rename(char* from, char* to)
{
    (void)from;
    (void)to;
    return 0;
}

struct DIRENTRY* psx_firstfile(char* pattern, struct DIRENTRY* dir)
{
    (void)pattern;
    (void)dir;
    return NULL;
}

struct DIRENTRY* psx_nextfile(struct DIRENTRY* dir)
{
    (void)dir;
    return NULL;
}
