/* CD streaming for movies (PsyQ libds St* functions).
 *
 * A movie (.STR) is a run of CD sectors interleaving video and XA audio. Each
 * video sector starts with a 32-byte StHEADER: which frame it belongs to,
 * its index in that frame (secCount) and how many sectors the frame has
 * (nSectors); the remaining 2016 bytes are compressed frame data.
 *
 * The game gives us a ring buffer (StSetRing) and repeatedly asks for the
 * next complete frame (StGetNext), then releases it (StFreeRing). We
 * assemble frames into that ring as [StHEADER][frame data], strictly in
 * order. When the ring is full the drive "waits": cd.c stops delivering
 * sectors until the game frees a frame, like the real library.
 *
 * TODO(audio): XA audio sectors of the movie are skipped for now.
 */
#include "pc_cd.h"
#include "pc_platform.h"
#include "pc_stream.h"
#include "psx_types.h"
#include <libds.h>

#include <string.h>
#include <time.h>

#define SECTOR_PAYLOAD 2016 /* data bytes after the 32-byte header */
#define HEADER_BYTES   32
#define MAX_SECTORS    64   /* a frame larger than this is rejected */
#define MAX_QUEUED     16   /* frames waiting in the ring */
#define STR_MAGIC      0x0160
/* Largest movie frame: the game's decode buffers are sized for 320x224, and
 * the header's width/height decide how much the MDEC writes into them. */
#define MAX_WIDTH      320
#define MAX_HEIGHT     224

/* Ring storage given by the game. */
static u_char* ring;
static uint32_t ringBytes;

/* Frames in the ring, oldest first. */
typedef struct {
    uint32_t offset; /* of the StHEADER copy inside the ring */
    uint32_t bytes;  /* header + data */
    int      taken;  /* returned by StGetNext, waiting for StFreeRing */
} RingFrame;

static RingFrame queue[MAX_QUEUED];
static int queueCount;

/* Frame being assembled from sectors. */
static struct {
    int      active;
    uint32_t frameCount;
    int      nSectors;
    int      received;
    uint64_t got;           /* bitmask of secCount values seen (< 64) */
    u_char   header[HEADER_BYTES];
    u_char   data[MAX_SECTORS * SECTOR_PAYLOAD];
} build;

static uint32_t lastFrameCount;
static int lastLba;
static int endFrame = -1;

int StCdIntrFlag; /* read by the game: no deferred interrupts on PC */

void StSetRing(u_long* ringAddr, u_long ringSizeSectors)
{
    ring = (u_char*)ringAddr;
    ringBytes = (ringAddr != NULL) ? (uint32_t)ringSizeSectors * 2048u : 0;
    queueCount = 0;
    build.active = 0;
}

void StUnSetRing(void)
{
    ring = NULL;
    ringBytes = 0;
    queueCount = 0;
    build.active = 0;
}

void StClearRing(void)
{
    queueCount = 0;
    build.active = 0;
}

void StSetStream(u_long mode, u_long startFrame, u_long endFrameArg, void (*func1)(), void (*func2)())
{
    (void)mode;
    (void)startFrame;
    (void)func1;
    (void)func2;
    endFrame = (int)endFrameArg; /* -1: no end */
}

void StCdInterrupt(void) {}

/* Finds room for `bytes` after the newest frame, wrapping to the start of
 * the ring if needed, without overlapping frames still in use. */
static int ring_alloc(uint32_t bytes, uint32_t* outOffset)
{
    uint32_t start, oldest;
    if (ring == NULL || bytes > ringBytes) {
        return 0;
    }
    if (queueCount == 0) {
        *outOffset = 0;
        return 1;
    }
    start = queue[queueCount - 1].offset + queue[queueCount - 1].bytes;
    oldest = queue[0].offset;
    /* "Wrapped" means the newest frame lies before the oldest one. It cannot
     * be decided from start >= oldest: after a wrap the newest frame may end
     * exactly at the oldest one (start == oldest, no free space). */
    if (queue[queueCount - 1].offset >= oldest) {
        /* Free space: [start, end of ring) and [0, oldest). */
        if (start + bytes <= ringBytes) {
            *outOffset = start;
            return 1;
        }
        if (bytes <= oldest) {
            *outOffset = 0;
            return 1;
        }
        return 0;
    }
    /* Already wrapped: free space is [start, oldest). */
    if (start + bytes <= oldest) {
        *outOffset = start;
        return 1;
    }
    return 0;
}

int pc_stream_wants_data(void) { return ring != NULL && queueCount < MAX_QUEUED; }

int pc_stream_sector(int lba, const u_char* data, int isVideo)
{
    StHEADER h;
    uint32_t total, offset;

    lastLba = lba;
    if (ring == NULL || !isVideo) {
        return 1; /* not streaming, or audio: consumed */
    }
    memcpy(&h, data, sizeof h);
    if (h.id != STR_MAGIC || h.nSectors == 0 || h.nSectors > MAX_SECTORS
        || h.secCount >= h.nSectors || h.width == 0 || h.height == 0 || (h.width & 15) != 0
        || (h.height & 15) != 0 || h.width > MAX_WIDTH || h.height > MAX_HEIGHT) {
        return 1; /* not a video sector we understand: skip it */
    }
    if (!build.active || build.frameCount != h.frameCount || build.nSectors != h.nSectors) {
        build.active = 1;
        build.frameCount = h.frameCount;
        build.nSectors = h.nSectors;
        build.received = 0;
        build.got = 0;
        memcpy(build.header, data, HEADER_BYTES);
    }
    if (!(build.got & (1ull << h.secCount))) {
        build.got |= 1ull << h.secCount;
        memcpy(build.data + (size_t)h.secCount * SECTOR_PAYLOAD, data + HEADER_BYTES, SECTOR_PAYLOAD);
        ++build.received;
    }
    if (build.received < build.nSectors) {
        return 1;
    }

    /* Frame complete: copy it into the ring (or ask the drive to wait). */
    total = HEADER_BYTES + (uint32_t)build.nSectors * SECTOR_PAYLOAD;
    if (queueCount >= MAX_QUEUED || !ring_alloc(total, &offset)) {
        return 0;
    }
    memcpy(ring + offset, build.header, HEADER_BYTES);
    memcpy(ring + offset + HEADER_BYTES, build.data, total - HEADER_BYTES);
    queue[queueCount].offset = offset;
    queue[queueCount].bytes = total;
    queue[queueCount].taken = 0;
    ++queueCount;
    lastFrameCount = build.frameCount;
    build.active = 0;
    return 1;
}

/* Returns 0 and the oldest unread frame, or 1 if none is ready yet.
 *
 * The game calls this in loops of thousands of iterations and gives up when
 * nothing arrives; on the PS1 such a loop lasted long enough for the drive to
 * read a frame. A miss here therefore lets the drive catch up and then waits
 * 20 microseconds, roughly the cost of the call on the PS1. */
u_long StGetNext(u_long** addr, u_long** header)
{
    int i;
    pc_cd_stream_poll();
    for (i = 0; i < queueCount; ++i) {
        if (!queue[i].taken) {
            queue[i].taken = 1;
            if (header != NULL) *header = (u_long*)(ring + queue[i].offset);
            if (addr != NULL) *addr = (u_long*)(ring + queue[i].offset + HEADER_BYTES);
            return 0;
        }
    }
    /* Wait only if the drive is still reading: if the stream stopped (end of
     * the image, read error, pause) the game's retry loop must run out fast
     * instead of sleeping 2000 x 2000 times. */
    if (pc_cd_is_streaming()) {
        struct timespec pause = { 0, 20000 };
        nanosleep(&pause, NULL);
    }
    return 1;
}

uint32_t pc_stream_frame_bytes(const void* data)
{
    int i;
    for (i = 0; i < queueCount; ++i) {
        if ((const u_char*)data == ring + queue[i].offset + HEADER_BYTES) {
            return queue[i].bytes - HEADER_BYTES;
        }
    }
    return 0;
}

/* Releases the frame whose data starts at `base` (frames are freed in order). */
u_long StFreeRing(u_long* base)
{
    int i;
    for (i = 0; i < queueCount; ++i) {
        if ((u_char*)base == ring + queue[i].offset + HEADER_BYTES) {
            memmove(&queue[i], &queue[i + 1], (size_t)(queueCount - i - 1) * sizeof queue[0]);
            --queueCount;
            return 0;
        }
    }
    return 1;
}

/* Position to resume reading from after a stall; returns the last frame
 * number read (the game restarts the movie when it is out of range). */
int StGetBackloc(DslLOC* loc)
{
    if (loc != NULL) {
        DsIntToPos(lastLba + 1, loc);
    }
    return (int)lastFrameCount;
}
