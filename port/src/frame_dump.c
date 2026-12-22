/* Optional frame dump for testing without a window: writes the displayed
 * image every N frames as binary PPM (convert with any image tool). */
#include "pc_audio.h"
#include "pc_frame_dump.h"
#include "pc_gpu.h"
#include "pc_platform.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>

static PC_HOST char dumpDir[512];
static PC_HOST int dumpEvery = 1;
static PC_HOST long dumpFirst; /* frames before this one are not dumped */
static long frameIndex; /* machine state: numbering continues after a load */
static PC_HOST FILE* indexFile; /* <dir>/index.txt, opened with the first image */
/* RGB buffer large enough for the whole VRAM; heap-allocated only when a
 * dump is requested (large static buffers must be avoided, see platform.c). */
#define RGB_BYTES (PC_VRAM_W * PC_VRAM_H * 3)
static PC_HOST uint8_t* image;

/* Guardrail: dumps stop while the target filesystem has less than 2 GiB or
 * 10% free (a full tmpfs /tmp once crashed the desktop's screen locker). */
static int disk_low(const char* dir)
{
    struct statvfs fs;
    unsigned long long avail, total;
    if (statvfs(dir, &fs) != 0) {
        return 0;
    }
    avail = (unsigned long long)fs.f_bavail * fs.f_frsize;
    total = (unsigned long long)fs.f_blocks * fs.f_frsize;
    return avail < (2ULL << 30) || avail < total / 10;
}

int pc_frame_dump_init(const char* dir, int every, long first)
{
    size_t len;
    if (dir == NULL) {
        return 0;
    }
    len = strlen(dir);
    if (len == 0 || len >= sizeof dumpDir - 32) {
        pc_log("frame dump: directory path is empty or too long");
        return 0;
    }
    if (image == NULL && (image = malloc(RGB_BYTES)) == NULL) {
        pc_log("frame dump: out of memory");
        return 0;
    }
    memcpy(dumpDir, dir, len + 1);
    dumpEvery = every > 0 ? every : 1;
    dumpFirst = first;
    return 1;
}

int pc_frame_dump_wanted(long index)
{
    return dumpDir[0] != '\0' && index >= dumpFirst && index % dumpEvery == 0;
}

void pc_frame_dump_frame(void)
{
    char path[sizeof dumpDir + 32];
    int w, h;
    FILE* f;

    long index = frameIndex++; /* counted always: a state keeps it */

    if (!pc_frame_dump_wanted(index)) {
        return;
    }
    if (disk_low(dumpDir)) {
        pc_log("frame dump: little free space left in %s, dumping stopped", dumpDir);
        dumpDir[0] = '\0';
        return;
    }
    if (!pc_gpu_snapshot(image, RGB_BYTES, &w, &h)) {
        return;
    }
    snprintf(path, sizeof path, "%s/frame_%06ld.ppm", dumpDir, index);
    f = fopen(path, "wb");
    if (f == NULL) {
        pc_log("frame dump: cannot write %s: %s", path, strerror(errno));
        dumpDir[0] = '\0'; /* stop trying */
        return;
    }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    if (fwrite(image, 3, (size_t)w * (size_t)h, f) != (size_t)w * (size_t)h) {
        pc_log("frame dump: short write to %s", path);
    }
    fclose(f);

    /* index.txt: "<frame> <audio frames dumped so far>" per image, so a
     * position in the audio dump can be matched to the picture shown. */
    if (indexFile == NULL) {
        snprintf(path, sizeof path, "%s/index.txt", dumpDir);
        indexFile = fopen(path, "w");
    }
    if (indexFile != NULL) {
        fprintf(indexFile, "%ld %lu\n", index, pc_audio_dump_frames());
        fflush(indexFile);
    }
}

/* Writes the whole 1024x512 VRAM as a 15-bit colour image (debugging aid:
 * shows textures, palettes and both frame buffers). */
int pc_vram_dump(const char* path)
{
    uint8_t* rgb;
    FILE* f;
    int x, y, ok;
    if (path == NULL || *path == '\0') {
        return 0;
    }
    rgb = malloc(RGB_BYTES);
    if (rgb == NULL) {
        pc_log("vram dump: out of memory");
        return 0;
    }
    for (y = 0; y < PC_VRAM_H; ++y) {
        for (x = 0; x < PC_VRAM_W; ++x) {
            uint16_t c = pc_vram[y][x];
            uint8_t* o = rgb + (y * PC_VRAM_W + x) * 3;
            o[0] = (uint8_t)((c & 0x1F) << 3);
            o[1] = (uint8_t)(((c >> 5) & 0x1F) << 3);
            o[2] = (uint8_t)(((c >> 10) & 0x1F) << 3);
        }
    }
    f = fopen(path, "wb");
    if (f == NULL) {
        pc_log("vram dump: cannot write %s: %s", path, strerror(errno));
        free(rgb);
        return 0;
    }
    fprintf(f, "P6\n%d %d\n255\n", PC_VRAM_W, PC_VRAM_H);
    ok = fwrite(rgb, 1, RGB_BYTES, f) == RGB_BYTES;
    ok = (fclose(f) == 0) && ok;
    if (!ok) {
        pc_log("vram dump: short write to %s", path);
    }
    free(rgb);
    return ok;
}
