/* Minimal ISO 9660 reader: finds a file's first sector and size on the disc.
 *
 * Used to locate overlay files (e.g. TITLE/TITLE.PRG) whose embedded data
 * blocks the PC build loads at startup. Only what a PS1 disc needs is
 * supported: the primary volume descriptor, nested directories, 8.3 names
 * with a ";1" version suffix. Every length read from the disc is checked
 * before use, since the image comes from outside the program.
 */
#include "pc_cd.h"
#include "pc_iso9660.h"
#include "pc_platform.h"

#include <ctype.h>
#include <stdint.h>
#include <string.h>

#define SECTOR_BYTES  2048
#define PVD_SECTOR    16
#define MAX_DIR_BYTES (64 * SECTOR_BYTES) /* PS1 directories are a few sectors */
#define MAX_DEPTH     8

static uint32_t le32(const unsigned char* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

/* Compares a directory record name ("TITLE.PRG;1") with a path component
 * ("TITLE.PRG"), ignoring case and the version suffix. */
static int name_matches(const unsigned char* rec, int len, const char* want, size_t wantLen)
{
    int i;
    int end = len;
    for (i = 0; i < len; ++i) {
        if (rec[i] == ';') {
            end = i;
            break;
        }
    }
    if (end > 0 && rec[end - 1] == '.') {
        --end; /* "NAME." for files without extension */
    }
    if ((size_t)end != wantLen) {
        return 0;
    }
    for (i = 0; i < end; ++i) {
        if (toupper(rec[i]) != toupper((unsigned char)want[i])) {
            return 0;
        }
    }
    return 1;
}

/* Searches one directory extent for `name`. On success fills lba/size/isDir. */
static int find_in_dir(uint32_t dirLba, uint32_t dirSize, const char* name, size_t nameLen,
    uint32_t* lba, uint32_t* size, int* isDir)
{
    unsigned char sector[SECTOR_BYTES];
    uint32_t offset;

    if (dirSize > MAX_DIR_BYTES) {
        return 0;
    }
    for (offset = 0; offset < dirSize; offset += SECTOR_BYTES) {
        uint32_t pos = 0;
        if (!pc_cd_read_sector((int)(dirLba + offset / SECTOR_BYTES), sector)) {
            return 0;
        }
        /* Records never cross a sector boundary; a 0 length ends the sector. */
        while (pos < SECTOR_BYTES) {
            const unsigned char* rec = sector + pos;
            unsigned recLen = rec[0];
            unsigned nameLenRec;
            if (recLen == 0) {
                break;
            }
            if (recLen < 34 || pos + recLen > SECTOR_BYTES) {
                return 0; /* malformed record */
            }
            nameLenRec = rec[32];
            if (33 + nameLenRec > recLen) {
                return 0;
            }
            if (name_matches(rec + 33, (int)nameLenRec, name, nameLen)) {
                *lba = le32(rec + 2);
                *size = le32(rec + 10);
                *isDir = (rec[25] & 2) != 0;
                return 1;
            }
            pos += recLen;
        }
    }
    return 0;
}

int pc_iso_find(const char* path, uint32_t* lba, uint32_t* size)
{
    unsigned char pvd[SECTOR_BYTES];
    uint32_t curLba, curSize;
    int isDir = 1;
    int depth = 0;

    if (path == NULL || lba == NULL || size == NULL) {
        return 0;
    }
    if (!pc_cd_read_sector(PVD_SECTOR, pvd) || pvd[0] != 1
        || memcmp(pvd + 1, "CD001", 5) != 0) {
        pc_log("iso: no ISO 9660 primary volume descriptor");
        return 0;
    }
    /* Root directory record at offset 156 of the PVD. */
    curLba = le32(pvd + 156 + 2);
    curSize = le32(pvd + 156 + 10);

    while (*path == '/') {
        ++path;
    }
    while (*path != '\0') {
        const char* slash = strchr(path, '/');
        size_t len = slash ? (size_t)(slash - path) : strlen(path);
        if (!isDir || ++depth > MAX_DEPTH || len == 0) {
            return 0;
        }
        if (!find_in_dir(curLba, curSize, path, len, &curLba, &curSize, &isDir)) {
            return 0;
        }
        path += len;
        while (*path == '/') {
            ++path;
        }
    }
    if (isDir) {
        return 0;
    }
    *lba = curLba;
    *size = curSize;
    return 1;
}

int pc_iso_read(uint32_t fileLba, uint32_t fileSize, uint32_t offset, void* out, uint32_t len)
{
    unsigned char sector[SECTOR_BYTES];
    unsigned char* dst = out;

    /* Overflow-safe bounds check of [offset, offset + len) within the file. */
    if (out == NULL || offset > fileSize || len > fileSize - offset) {
        return 0;
    }
    while (len > 0) {
        uint32_t inSector = offset % SECTOR_BYTES;
        uint32_t chunk = SECTOR_BYTES - inSector;
        if (chunk > len) {
            chunk = len;
        }
        if (!pc_cd_read_sector((int)(fileLba + offset / SECTOR_BYTES), sector)) {
            return 0;
        }
        memcpy(dst, sector + inSector, chunk);
        dst += chunk;
        offset += chunk;
        len -= chunk;
    }
    return 1;
}
