/* Overlay data reset (see the "Overlay data reset" note in CMakeLists.txt).
 *
 * The PS1 reads each .PRG overlay from the disc whenever the game loads it,
 * so the overlay's static variables start again from their initial values.
 * The port links every overlay into the executable, so without help those
 * variables would keep whatever the previous visit left. Example: closing
 * the in-game menu waits for MAINMENU.PRG's quitDelay() counter to reach 5;
 * it only returns to 0 because the menu overlay is reloaded, so on the PC
 * the second menu close waited forever (found by the QA monkey run).
 *
 * At startup each overlay's data section (gathered by overlays.ld) is
 * copied; when the game's CD queue finishes reading an overlay file
 * (main.c processCdQueue), the copy is put back. */
#include "pc_iso9660.h"
#include "pc_platform.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char* discPath; /* file on the disc, e.g. "MENU/MAINMENU.PRG" */
    char* start;          /* the overlay's data in the executable */
    char* end;
    void* snapshot;       /* initial contents, taken at startup */
    uint32_t lba;         /* first sector of the file; 0 = not on the disc */
} PcOverlay;

/* Linker-script symbols (overlays.ld) for each overlay's data. */
#define PC_OVERLAY(unit, path) extern char __vsovl_##unit##_start[], __vsovl_##unit##_end[];
#include "pc_overlay_table.h"
#undef PC_OVERLAY

static PC_HOST PcOverlay overlays[] = { /* addresses + startup snapshots */
#define PC_OVERLAY(unit, path) { path, __vsovl_##unit##_start, __vsovl_##unit##_end, NULL, 0 },
#include "pc_overlay_table.h"
#undef PC_OVERLAY
};

#define OVERLAY_COUNT (sizeof overlays / sizeof overlays[0])

/* Called once the disc image is open and before any game code runs. */
void pc_overlay_data_init(void)
{
    size_t i, withData = 0;
    for (i = 0; i < OVERLAY_COUNT; ++i) {
        PcOverlay* o = &overlays[i];
        size_t size = (size_t)(o->end - o->start);
        uint32_t fileSize;
        if (!pc_iso_find(o->discPath, &o->lba, &fileSize)) {
            pc_log("overlay %s not found on the disc: its data is never reset", o->discPath);
            o->lba = 0;
            continue;
        }
        if (size == 0) {
            continue; /* overlays without writable data exist (SCREFF2) */
        }
        ++withData;
        o->snapshot = malloc(size);
        if (o->snapshot == NULL) {
            pc_log("out of memory saving overlay data");
            exit(1);
        }
        memcpy(o->snapshot, o->start, size);
    }
    /* overlays.ld matches objects by their CMake path; if that layout ever
     * changes every section comes out empty and nothing would be reset. */
    if (withData == 0) {
        pc_log("overlays.ld captured no overlay data: check the object paths it matches");
        exit(1);
    }
}

/* The game finished reading `lba` from the disc: reset that overlay's
 * data if it is an overlay file. With VS_TRACE_OVERLAYS=1 in the
 * environment, every overlay load is logged with its frame (debugging: which
 * effect plug-ins an attack or spell loads). */
void pc_overlay_loaded(unsigned int lba)
{
    static PC_HOST int trace = -1;
    size_t i;
    int known = 0;
    if (trace < 0) {
        const char* e = getenv("VS_TRACE_OVERLAYS");
        trace = e != NULL && *e != '\0' && *e != '0';
    }
    for (i = 0; i < OVERLAY_COUNT; ++i) {
        PcOverlay* o = &overlays[i];
        if (o->lba != 0 && o->lba == lba) {
            known = 1;
            if (trace) {
                pc_log("overlay: frame %ld: %s loaded", pc_frames_shown(), o->discPath);
            }
            if (o->snapshot != NULL) {
                memcpy(o->start, o->snapshot, (size_t)(o->end - o->start));
            }
        }
    }
    if (trace && !known) {
        pc_log("overlay: frame %ld: read at lba %u (not an overlay)", pc_frames_shown(), lba);
    }
}
