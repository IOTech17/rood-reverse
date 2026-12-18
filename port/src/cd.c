/* CD-ROM layer: PsyQ libds on top of the user's raw disc image.
 *
 * The PS1 game drives the CD through libds: it queues a command (DsPacket),
 * receives "command complete" in a callback, then starts the "ready system",
 * which raises one "data ready" interrupt per sector; the game copies each
 * sector out with DsGetSector from inside that callback.
 *
 * On PC we keep that exact protocol so the game's own loader (main.c) runs
 * unchanged. Interrupts become events that are delivered at safe points
 * (pc_cd_pump, called once per emulated vertical blank), never re-entrantly
 * from inside a libds call. That matches the PS1, where the callbacks ran
 * asynchronously after the call had returned.
 *
 * Image format: a single-track "MODE2/2352" .bin (raw 2352-byte sectors), as
 * produced by common dumping tools. Only Mode 2 Form 1 data reads are
 * implemented; XA audio and movie streaming are delivered as "complete, no
 * data" for now (see the TODOs).
 */
#include "pc_cd.h"
#include "pc_platform.h"
#include "psx_types.h"
#include <libds.h>

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#define RAW_SECTOR_BYTES  2352 /* sync + header + subheader + data + EDC/ECC */
#define DATA_OFFSET       24   /* 12 sync + 4 header + 8 subheader (Mode 2) */
#define DATA_BYTES        2048 /* Mode 2 Form 1 user data */
#define PREGAP_SECTORS    150  /* MSF 00:02:00 is LBA 0 */

/* How many sectors are delivered per emulated vblank. The PS1 drive reads at
 * 150 sectors/s in double speed, i.e. 2.5 per 60 Hz frame. Some game code
 * consumes a 16-sector ring buffer at that pace, so delivering much faster
 * could overwrite sectors it has not read yet: keep the original rate. */
#define SECTORS_PER_VBLANK_X2 5 /* 5 sectors per 2 vblanks = 150/s at 60 Hz */

static struct {
    FILE* image;
    long  sectorCount;      /* number of raw sectors in the image */

    DslLOC loc;             /* last position set by Setloc/DsPacket */
    int    lba;             /* next sector to read */

    /* Pending "command complete" event for the last queued command. */
    DslCB commandCallback;
    int   commandPending;
    u_char commandIntr;
    int   commandId;        /* monotonically increasing, never 0 */

    /* Ready system (sector delivery). */
    DslRCB readyCallback;   /* set by DsStartReadySystem */
    DslCB  readyCallbackLegacy; /* DsReadyCallback; used by XA streaming */
    int    reading;         /* a data read is in progress */
    int    readySystemOn;
    int    sectorsLeft;     /* -1 = until stopped */
    int    vblankParity;

    /* Last sector fetched, copied out by DsGetSector. */
    u_char sector[DATA_BYTES];
    int    sectorValid;
} cd;

static int to_bcd(int v) { return ((v / 10) << 4) | (v % 10); }
static int from_bcd(int v) { return ((v >> 4) & 0xF) * 10 + (v & 0xF); }

int pc_cd_open(const char* path)
{
    struct stat st;

    if (path == NULL || *path == '\0') {
        pc_log("cd: no disc image given (use --disc PATH or VS_DISC)");
        return 0;
    }
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        pc_log("cd: cannot use '%s': %s", path, strerror(errno ? errno : EINVAL));
        return 0;
    }
    if (st.st_size <= 0 || st.st_size % RAW_SECTOR_BYTES != 0) {
        pc_log("cd: '%s' is not a raw 2352-byte-sector image (size %lld)", path,
            (long long)st.st_size);
        return 0;
    }
    cd.image = fopen(path, "rb");
    if (cd.image == NULL) {
        pc_log("cd: cannot open '%s': %s", path, strerror(errno));
        return 0;
    }
    cd.sectorCount = (long)(st.st_size / RAW_SECTOR_BYTES);
    pc_log("cd: using '%s' (%ld sectors)", path, cd.sectorCount);
    return 1;
}

void pc_cd_close(void)
{
    if (cd.image != NULL) {
        fclose(cd.image);
        cd.image = NULL;
    }
}

int pc_cd_read_sector(int lba, void* out)
{
    u_char raw[RAW_SECTOR_BYTES];

    if (cd.image == NULL || lba < 0 || lba >= cd.sectorCount) {
        return 0;
    }
    /* 64-bit offset: a 700 MiB image overflows a 32-bit long on -m32. */
    if (fseeko(cd.image, (off_t)lba * RAW_SECTOR_BYTES, SEEK_SET) != 0
        || fread(raw, 1, sizeof raw, cd.image) != sizeof raw) {
        return 0;
    }
    memcpy(out, raw + DATA_OFFSET, DATA_BYTES);
    return 1;
}

/* ---- Position helpers -------------------------------------------------- */

DslLOC* DsIntToPos(int i, DslLOC* p)
{
    int abs = i + PREGAP_SECTORS;
    if (p == NULL) {
        return NULL;
    }
    p->minute = (u_char)to_bcd(abs / (75 * 60));
    p->second = (u_char)to_bcd((abs / 75) % 60);
    p->sector = (u_char)to_bcd(abs % 75);
    p->track = 0;
    return p;
}

int DsPosToInt(DslLOC* p)
{
    if (p == NULL) {
        return 0;
    }
    return (from_bcd(p->minute) * 60 + from_bcd(p->second)) * 75 + from_bcd(p->sector)
         - PREGAP_SECTORS;
}

/* ---- Commands ---------------------------------------------------------- */

int DsInit(void) { return cd.image != NULL; }

int DsSystemStatus(void) { return cd.image != NULL ? DslReady : DslNoCD; }

void DsFlush(void)
{
    cd.commandPending = 0;
    cd.reading = 0;
}

/* Executes command `com` immediately and returns 1 (accepted). */
static int execute(u_char com, u_char* param)
{
    switch (com) {
    case DslSetloc:
        if (param != NULL) {
            memcpy(&cd.loc, param, sizeof cd.loc);
            cd.lba = DsPosToInt(&cd.loc);
        }
        break;
    case DslPause:
    case DslStop:
        cd.reading = 0;
        break;
    case DslReadN:
    case DslReadS:
        cd.reading = 1;
        break;
    case DslSeekL:
    case DslSeekP:
    case DslSetmode:
    case DslSetfilter:
    case DslNop:
    case DslStandby:
    case DslMute:
    case DslDemute:
    default:
        break; /* nothing to emulate */
    }
    return 1;
}

/* Queues the "complete" event for the last command, delivered by the pump. */
static int complete_later(DslCB callback)
{
    cd.commandCallback = callback;
    cd.commandIntr = DslComplete;
    cd.commandPending = 1;
    if (++cd.commandId <= 0) {
        cd.commandId = 1; /* 0 means "failed" to the game */
    }
    return cd.commandId;
}

int DsControlB(u_char com, u_char* param, u_char* result)
{
    if (result != NULL) {
        memset(result, 0, 8);
    }
    return execute(com, param);
}

int DsControl(u_char com, u_char* param, u_char* result) { return DsControlB(com, param, result); }

int DsCommand(u_char com, u_char* param, DslCB cbsync, int count)
{
    (void)count;
    execute(com, param);
    return complete_later(cbsync);
}

int DsPacket(u_char mode, DslLOC* pos, u_char com, DslCB func, int count)
{
    (void)mode;
    (void)count;
    if (pos != NULL) {
        execute(DslSetloc, (u_char*)pos);
    }
    execute(com, NULL);
    return complete_later(func);
}

DslCB DsReadyCallback(DslCB func)
{
    DslCB old = cd.readyCallbackLegacy;
    cd.readyCallbackLegacy = func;
    return old;
}

int DsStartReadySystem(DslRCB func, int count)
{
    cd.readyCallback = func;
    cd.sectorsLeft = count;
    cd.readySystemOn = 1;
    return 1;
}

void DsEndReadySystem(void)
{
    cd.readySystemOn = 0;
    cd.readyCallback = NULL;
}

/* Copies `size` 32-bit words of the last delivered sector. */
int DsGetSector(void* madr, int size)
{
    size_t bytes;
    if (madr == NULL || size <= 0 || !cd.sectorValid) {
        return 0;
    }
    bytes = (size_t)size * 4;
    if (bytes > DATA_BYTES) {
        bytes = DATA_BYTES; /* never read past the sector buffer */
    }
    memcpy(madr, cd.sector, bytes);
    return 1;
}

/* Audio mixing volume for CD audio: handled by the sound layer later. */
int DsMix(DslATV* vol)
{
    (void)vol;
    return 1;
}

/* ---- Event delivery ---------------------------------------------------- */

void pc_cd_pump(void)
{
    u_char result[8] = { 0 };
    int budget;

    /* 1. Command completion. Cleared before the call: the callback may queue
     *    a new command. */
    if (cd.commandPending) {
        DslCB cb = cd.commandCallback;
        u_char intr = cd.commandIntr;
        cd.commandPending = 0;
        if (cb != NULL) {
            cb(intr, result);
        }
    }

    /* 2. XA / real-time streams (DsReadyCallback without the ready system).
     *    TODO(audio): decode XA ADPCM; for now report the stream as ended so
     *    the game's state machine returns to idle instead of waiting forever. */
    if (cd.reading && !cd.readySystemOn && cd.readyCallbackLegacy != NULL) {
        DslCB cb = cd.readyCallbackLegacy;
        cd.reading = 0;
        cb(DslComplete, result);
    }

    /* 3. Data sectors for the ready system, at the original drive speed. */
    cd.vblankParity ^= 1;
    budget = cd.vblankParity ? (SECTORS_PER_VBLANK_X2 + 1) / 2 : SECTORS_PER_VBLANK_X2 / 2;
    while (budget-- > 0 && cd.reading && cd.readySystemOn && cd.readyCallback != NULL) {
        DslRCB cb = cd.readyCallback;
        if (cd.sectorsLeft == 0) {
            break;
        }
        if (!pc_cd_read_sector(cd.lba, cd.sector)) {
            pc_log("cd: read error at LBA %d", cd.lba);
            cd.sectorValid = 0;
            cd.reading = 0;
            cb(DslDiskError, result, NULL);
            break;
        }
        cd.sectorValid = 1;
        ++cd.lba;
        if (cd.sectorsLeft > 0) {
            --cd.sectorsLeft;
        }
        cb(DslDataReady, result, NULL); /* may call DsGetSector / DsEndReadySystem */
    }
}
