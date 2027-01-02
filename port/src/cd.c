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
 * implemented, as are real-time XA audio (DslModeRT: music and voices,
 * played through xa.c) and movie streaming. Previously XA was delivered as "complete, no
 * data" for now (see the TODOs). Movie streaming (DsRead2) hands video
 * sectors to stream.c, which assembles frames into the game's ring buffer,
 * and audio sectors to xa.c, which the SPU mixer plays.
 */
#define _GNU_SOURCE
#include "pc_clock.h"
#include "pc_cd.h"
#include "pc_platform.h"
#include "pc_stream.h"
#include "pc_xa.h"
#include "psx_types.h"
#include <libcd.h>
#include <libds.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define RAW_SECTOR_BYTES  2352 /* sync + header + subheader + data + EDC/ECC */
#define DATA_OFFSET       24   /* 12 sync + 4 header + 8 subheader (Mode 2) */
#define DATA_BYTES        2048 /* Mode 2 Form 1 user data */
#define PREGAP_SECTORS    150  /* MSF 00:02:00 is LBA 0 */

/* How many sectors are delivered per emulated vblank. The PS1 drive reads at
 * 150 sectors/s in double speed, i.e. 2.5 per 60 Hz frame. Some game code
 * consumes a 16-sector ring buffer at that pace, so delivering much faster
 * could overwrite sectors it has not read yet: keep the original rate. */
#define SECTORS_PER_VBLANK_X2 5 /* 5 sectors per 2 vblanks = 150/s at 60 Hz */

/* --fast-loading: a file comes whole as soon as it is asked for. The game
 * reads files straight into place (main.c, cdBufferModeNone), not through the
 * ring buffer. Movies and streamed music keep the drive's speed. */
PC_HOST int pc_cd_fast;

/* The disc image (host side, not in save states). */
static PC_HOST FILE* discImage;
static PC_HOST long discSectors; /* number of raw sectors in the image */

static struct {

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
    int    streaming;       /* DsRead2: sectors go to the movie stream */
    u_char mode;            /* last DslSetmode / DsPacket mode byte */

    /* Real-time XA audio (DsPacket with DslModeRT and DslReadS): the drive
     * plays the audio sectors matching the filter, nothing is delivered. */
    int     xaPlaying;
    DslFILTER xaFilter;     /* DslSetfilter: file and channel to play */
    int64_t xaClockNs;      /* host time up to which XA sectors were read */
    int64_t streamClockNs;  /* host time up to which stream sectors were read */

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
    if (stat(path, &st) != 0) {
        pc_log("cd: cannot use '%s': %s", path, strerror(errno));
        return 0;
    }
    if (!S_ISREG(st.st_mode)) {
        pc_log("cd: cannot use '%s': not a regular file", path);
        return 0;
    }
    if (st.st_size <= 0 || st.st_size % RAW_SECTOR_BYTES != 0) {
        pc_log("cd: '%s' is not a raw 2352-byte-sector image (size %lld)", path,
            (long long)st.st_size);
        return 0;
    }
    discImage = fopen(path, "rb");
    if (discImage == NULL) {
        pc_log("cd: cannot open '%s': %s", path, strerror(errno));
        return 0;
    }
    discSectors = (long)(st.st_size / RAW_SECTOR_BYTES);
    pc_log("cd: using '%s' (%ld sectors)", path, discSectors);
    return 1;
}

/* The sector that sector_ready() found in memory, for the read that follows:
 * by then the system may have dropped it. */
static PC_HOST struct { int lba; u_char raw[RAW_SECTOR_BYTES]; } held = { -1 };

void pc_cd_close(void)
{
    if (discImage != NULL) {
        fclose(discImage);
        discImage = NULL;
        held.lba = -1;
    }
}

#define AHEAD_SECTORS 256

/* VS_SLOW_DISK=MS (sound_check.py): a pretended disk that takes MS for each
 * piece of AHEAD_SECTORS. Returns how long sector lba still takes. */
static int64_t slow_disk_ns(int lba)
{
    static PC_HOST int ms = -1, from = -AHEAD_SECTORS;
    static PC_HOST int64_t there;
    if (ms < 0) {
        const char* e = getenv("VS_SLOW_DISK");
        ms = e != NULL ? atoi(e) : 0;
    }
    if (ms == 0 || pc_clock_is_virtual() || pc_frames_shown() == 0) { /* not while starting */
        return 0;
    }
    if (lba < from || lba >= from + AHEAD_SECTORS) {
        from = lba;
        there = pc_clock_ns() + ms * 1000000LL;
    }
    return there - pc_clock_ns();
}

/* Reads a full 2352-byte raw sector (sync, header, subheader, data). */
static int read_raw(int lba, u_char raw[RAW_SECTOR_BYTES])
{
    if (discImage == NULL || lba < 0 || lba >= discSectors) {
        return 0;
    }
    if (lba == held.lba) {
        memcpy(raw, held.raw, RAW_SECTOR_BYTES);
        return 1;
    }
    if (slow_disk_ns(lba) > 0) {
        pc_clock_sleep_ns(slow_disk_ns(lba));
    }
    return pread64(fileno(discImage), raw, RAW_SECTOR_BYTES, (off64_t)lba * RAW_SECTOR_BYTES) == RAW_SECTOR_BYTES;
}

/* Whether the drive has reached cd.lba: the sector can be read without waiting
 * for the PC's disk, which could hold up the picture and the sound for 100 ms and
 * more. If not, it is asked for with what follows, and comes at a later call, as
 * from the PS1's drive. It is asked for again every ASK_NS: a PC short of memory
 * drops what it has just read. After LATE_NS, or where the system cannot tell,
 * the caller waits for it after all. */
#define ASK_NS        200000000LL
#define LATE_NS       10000000000LL

static int sector_ready(void)
{
    static PC_HOST int asked = -1;
    static PC_HOST int64_t sinceNs, askedNs;
    struct iovec to = { held.raw, sizeof held.raw };
    off64_t at = (off64_t)cd.lba * RAW_SECTOR_BYTES;
    struct timespec t;
    ssize_t got;
    int64_t now;

    if (pc_clock_is_virtual() || discImage == NULL) {
        return 1;
    }
    held.lba = -1;
    if (slow_disk_ns(cd.lba) > 0) {
        return 0;
    }
    got = preadv64v2(fileno(discImage), &to, 1, at, RWF_NOWAIT);
    if (got == RAW_SECTOR_BYTES || got == 0 || (got < 0 && errno != EAGAIN)) { /* 0: past the end */
        asked = -1;
        held.lba = got == RAW_SECTOR_BYTES ? cd.lba : -1;
        return 1;
    }
    clock_gettime(CLOCK_MONOTONIC, &t);
    now = (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
    if (asked != cd.lba) {
        asked = cd.lba;
        sinceNs = now;
        askedNs = now - ASK_NS;
    }
    if (now - askedNs >= ASK_NS) {
        askedNs = now;
        posix_fadvise64(fileno(discImage), at, AHEAD_SECTORS * RAW_SECTOR_BYTES, POSIX_FADV_WILLNEED);
    }
    return now - sinceNs > LATE_NS;
}

int pc_cd_read_sector(int lba, void* out)
{
    u_char raw[RAW_SECTOR_BYTES];
    if (out == NULL || !read_raw(lba, raw)) {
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

int DsInit(void) { return discImage != NULL; }

int DsSystemStatus(void) { return discImage != NULL ? DslReady : DslNoCD; }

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
        cd.streaming = 0;
        cd.xaPlaying = 0;
        break;
    case DslReadN:
    case DslReadS:
        cd.reading = 1;
        cd.streaming = 0; /* an ordinary read ends a movie stream */
        cd.xaPlaying = 0; /* ... and XA playback */
        break;
    case DslSetmode:
        if (param != NULL) {
            cd.mode = param[0];
        }
        break;
    case DslSetfilter:
        if (param != NULL) {
            memcpy(&cd.xaFilter, param, sizeof cd.xaFilter);
        }
        break;
    case DslSeekL:
    case DslSeekP:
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

static void start_xa(void);

int DsPacket(u_char mode, DslLOC* pos, u_char com, DslCB func, int count)
{
    (void)count;
    cd.mode = mode;
    if (pos != NULL) {
        execute(DslSetloc, (u_char*)pos);
    }
    if (com == DslReadS && (mode & DslModeRT)) {
        start_xa(); /* real-time audio: played, not delivered */
    } else {
        execute(com, NULL);
    }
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

/* CD audio volumes on their way to the SPU (the drive's attenuators).
 * Field order, as the libcd/libds structures and the game use them: val0
 * CD left to SPU left, val1 CD left to SPU right, val2 CD right to SPU
 * right, val3 CD right to SPU left (psx-spx, "CDROM Audio Volume"; the
 * comments in libcd.h swap val1/val2, but the game's stereo setting,
 * val0 = val2 = volume and val1 = val3 = 0, only makes sense this way). */
int DsMix(DslATV* vol)
{
    if (vol != NULL) {
        pc_xa_set_mix(vol->val0, vol->val1, vol->val2, vol->val3);
    }
    return 1;
}

int CdMix(CdlATV* vol)
{
    if (vol != NULL) {
        pc_xa_set_mix(vol->val0, vol->val1, vol->val2, vol->val3);
    }
    return 1;
}

/* Double speed: 150 sectors per second. */
#define STREAM_SECTOR_NS (1000000000LL / 150)
/* Read-ahead the drive may accumulate while the game is busy. */
#define STREAM_MAX_BURST 16

/* Real or virtual time (pc_clock.h). */
static int64_t now_ns(void) { return pc_clock_ns(); }

/* Starts streaming from `pos` (movies). Sectors are delivered to stream.c. */
int DsRead2(DslLOC* pos, int mode)
{
    (void)mode;
    if (pos == NULL || discImage == NULL) {
        return 0;
    }
    cd.lba = DsPosToInt(pos);
    cd.streaming = 1;
    cd.reading = 0;
    cd.streamClockNs = now_ns();
    pc_xa_reset();
    return 1;
}

/* Subheader submode bits (CD-ROM XA). */
#define SUBMODE_VIDEO 0x02
#define SUBMODE_AUDIO 0x04
#define SUBMODE_DATA  0x08
#define SUBMODE_EOF   0x80

/* Delivers up to `budget` stream sectors. Returns how many were consumed;
 * stops early when the ring is full (the drive waits for the game) or the
 * disc is late (*late: the rest is due as soon as it is there). */
static int pump_stream(int budget, int* late)
{
    u_char raw[RAW_SECTOR_BYTES];
    int done = 0;
    while (done < budget && cd.streaming && pc_stream_wants_data()) {
        int submode;
        if (!sector_ready()) {
            *late = 1;
            return done;
        }
        if (!read_raw(cd.lba, raw)) {
            pc_log("cd: stream read error at LBA %d", cd.lba);
            cd.streaming = 0;
            return done;
        }
        submode = raw[16 + 2];
        if (submode & SUBMODE_AUDIO) {
            pc_xa_sector(raw); /* the movie's soundtrack */
        } else if (!pc_stream_sector(cd.lba, raw + DATA_OFFSET,
                (submode & (SUBMODE_VIDEO | SUBMODE_DATA)) && !(submode & SUBMODE_AUDIO))) {
            return done; /* ring full: deliver this sector again next time */
        }
        ++cd.lba;
        ++done;
    }
    return done;
}

int pc_cd_is_streaming(void) { return cd.streaming; }

/* Movie streaming runs on the host clock rather than per vblank: the game
 * polls for frames in tight loops (StGetNext) whose duration on the PS1 gave
 * the drive time to read, so sectors must be able to arrive between vblanks. */
void pc_cd_stream_poll(void)
{
    int64_t now, due;
    if (!cd.streaming) {
        return;
    }
    now = now_ns();
    if (now - cd.streamClockNs > STREAM_MAX_BURST * STREAM_SECTOR_NS) {
        cd.streamClockNs = now - STREAM_MAX_BURST * STREAM_SECTOR_NS;
    }
    due = (now - cd.streamClockNs) / STREAM_SECTOR_NS;
    if (due > 0) {
        int late = 0;
        int done = pump_stream((int)due, &late);
        if (late) {
            cd.streamClockNs += done * STREAM_SECTOR_NS;
        } else if (done < due) {
            cd.streamClockNs = now; /* stalled on a full ring: no credit */
        } else {
            cd.streamClockNs += due * STREAM_SECTOR_NS;
        }
    }
}

/* ---- Real-time XA audio ---------------------------------------------- */

/* Sectors per second: double speed if DslModeSpeed is set. */
static int64_t xa_sector_ns(void)
{
    return 1000000000LL / ((cd.mode & DslModeSpeed) ? 150 : 75);
}

static void start_xa(void)
{
    cd.reading = 0;
    cd.streaming = 0;
    cd.xaPlaying = 1;
    cd.xaClockNs = now_ns();
    pc_xa_reset();
}

/* Reads the XA sectors due on the host clock (at most a short burst after a
 * stall) and plays those matching the filter. At the end of the track (a
 * matching sector with the end-of-file flag) or of the disc, playback stops
 * and the game's ready callback gets DslComplete, which its state machine
 * treats as "track finished". */
static void pump_xa(u_char* result)
{
    u_char raw[RAW_SECTOR_BYTES];
    int64_t now = now_ns(), step = xa_sector_ns();
    int ended = 0;

    if (now - cd.xaClockNs > 16 * step) {
        cd.xaClockNs = now - 16 * step;
    }
    while (cd.xaPlaying && now - cd.xaClockNs >= step) {
        u_char submode;
        if (!sector_ready()) {
            break; /* the rest follows as soon as it is there */
        }
        cd.xaClockNs += step;
        if (!read_raw(cd.lba, raw)) {
            ended = 1; /* past the end of the image */
            break;
        }
        ++cd.lba;
        submode = raw[16 + 2];
        if ((submode & SUBMODE_AUDIO)
            && (!(cd.mode & DslModeSF)
                || (raw[16] == cd.xaFilter.file && raw[16 + 1] == cd.xaFilter.chan))) {
            pc_xa_sector(raw);
            if (submode & SUBMODE_EOF) {
                ended = 1;
                break;
            }
        }
    }
    if (ended) {
        DslCB cb = cd.readyCallbackLegacy;
        cd.xaPlaying = 0;
        if (cb != NULL) {
            cb(DslComplete, result);
        }
    }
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

    /* 2. Real-time XA audio (music, voices). */
    if (cd.xaPlaying) {
        pump_xa(result);
    }

    /* 3. Data sectors (ready system or movie stream), at the original drive
     *    speed. */
    cd.vblankParity ^= 1;
    budget = cd.vblankParity ? (SECTORS_PER_VBLANK_X2 + 1) / 2 : SECTORS_PER_VBLANK_X2 / 2;
    if (cd.streaming) {
        pc_cd_stream_poll();
        return;
    }
    while ((budget-- > 0 || pc_cd_fast) && cd.reading && cd.readySystemOn && cd.readyCallback != NULL) {
        DslRCB cb = cd.readyCallback;
        if (cd.sectorsLeft == 0 || !sector_ready()) {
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
