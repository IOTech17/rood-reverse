/* Checks the file a player chose as the game's disc (pc_settings.h) and says
 * in plain words what is wrong with it. The file is only ever read.
 *
 * The port reads the disc by position, like the PS1, and needs the sound and
 * movie sectors as they are on it: only a whole raw image (2352 bytes per
 * sector) will do. A .cue names one; a folder may hold one. */
#include "pc_cd.h"
#include "pc_iso9660.h"
#include "pc_platform.h"
#include "pc_settings.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define RAW       2352
#define PVD       16
#define GAME_EXE  "SLUS_010.40"
#define GAME_NAME "Vagrant Story, US version (SLUS-01040)"
/* CRC-32 of the copy the port is tested with: the program file, the image. */
#define EXE_CRC   0x130240E8u
#define IMAGE_CRC 0xEB695A2Eu

static uint32_t crcTable[256];

static void crc_init(void)
{
    uint32_t i;
    int k;
    for (i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (k = 0; k < 8; ++k) {
            c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        }
        crcTable[i] = c;
    }
}

static uint32_t crc_add(uint32_t crc, const unsigned char* p, size_t n)
{
    while (n-- > 0) {
        crc = crcTable[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    }
    return crc;
}

static int has_ext(const char* path, const char* ext)
{
    size_t n = strlen(path), e = strlen(ext);
    return n > e && strcasecmp(path + n - e, ext) == 0;
}

/* The image a .cue names: its first FILE, next to the .cue. */
static int from_cue(const char* cue, char* image, int size)
{
    char line[1200];
    int found = 0;
    FILE* f = fopen(cue, "r");
    if (f == NULL) {
        return 0;
    }
    while (!found && fgets(line, sizeof line, f) != NULL) {
        char* p = line + strspn(line, " \t\xEF\xBB\xBF");
        char* end;
        const char* slash = strrchr(cue, '/');
        if (strncasecmp(p, "FILE", 4) != 0) {
            continue;
        }
        p += 4 + strspn(p + 4, " \t");
        end = *p == '"' ? strchr(++p, '"') : strpbrk(p, " \t\r\n");
        if (end == NULL) {
            break;
        }
        *end = '\0';
        found = (*p == '/' ? snprintf(image, (size_t)size, "%s", p)
                           : snprintf(image, (size_t)size, "%.*s%s", slash ? (int)(slash - cue + 1) : 0, cue, p))
            < size;
    }
    fclose(f);
    return found;
}

/* The image in a folder: a .bin or .img of a disc's size. Returns how many
 * there are; *extracted: it holds the disc's files instead. */
static int from_folder(const char* dir, char* image, int size, int* extracted)
{
    DIR* d = opendir(dir);
    struct dirent* e;
    int count = 0;
    *extracted = 0;
    if (d == NULL) {
        return 0;
    }
    while ((e = readdir(d)) != NULL) {
        char path[1024];
        struct stat st;
        if (strcasecmp(e->d_name, GAME_EXE) == 0 || strcasecmp(e->d_name, "SYSTEM.CNF") == 0) {
            *extracted = 1;
        }
        if ((has_ext(e->d_name, ".bin") || has_ext(e->d_name, ".img"))
            && snprintf(path, sizeof path, "%s/%s", dir, e->d_name) < (int)sizeof path && stat(path, &st) == 0
            && S_ISREG(st.st_mode) && st.st_size > (100 << 20)) {
            snprintf(image, (size_t)size, "%s", path);
            ++count;
        }
    }
    closedir(d);
    return count;
}

/* The container formats people meet, by their first bytes. */
static const char* packed_as(const unsigned char* h)
{
    if (memcmp(h, "MComprHD", 8) == 0) return "a CHD file";
    if (memcmp(h, "PK\3\4", 4) == 0) return "a ZIP archive";
    if (memcmp(h, "7z\xBC\xAF", 4) == 0) return "a 7z archive";
    if (memcmp(h, "Rar!", 4) == 0) return "a RAR archive";
    if (memcmp(h, "ECM", 4) == 0) return "an ECM file";
    if (memcmp(h, "\0PBP", 4) == 0) return "an EBOOT.PBP file";
    if (memcmp(h, "CISO", 4) == 0) return "a CSO file";
    return NULL;
}

/* The program SYSTEM.CNF starts, e.g. "SLUS_010.40". */
static int boot_name(char* out, size_t size)
{
    char text[512];
    uint32_t lba, bytes;
    char* p;
    size_t n;
    if (!pc_iso_find("SYSTEM.CNF", &lba, &bytes)) {
        return 0;
    }
    bytes = bytes < sizeof text - 1 ? bytes : sizeof text - 1;
    if (!pc_iso_read(lba, bytes, 0, text, bytes)) {
        return 0;
    }
    text[bytes] = '\0';
    p = strstr(text, "cdrom:");
    if (p == NULL) {
        return 0;
    }
    p += 6 + strspn(p + 6, "\\/");
    n = strcspn(p, "; \r\n");
    if (n == 0 || n >= size) {
        return 0;
    }
    memcpy(out, p, n);
    out[n] = '\0';
    for (p = out; *p != '\0'; ++p) {
        *p = isprint((unsigned char)*p) ? (char)toupper((unsigned char)*p) : '?';
    }
    return 1;
}

/* The checks inside the opened image. */
static int check_contents(long long sectors, char* message, size_t size)
{
    unsigned char pvd[2048];
    char boot[32];
    uint32_t lba, bytes, whole, crc = 0xFFFFFFFFu;
    unsigned char* exe;
    if (!pc_cd_read_sector(PVD, pvd) || pvd[0] != 1 || memcmp(pvd + 1, "CD001", 5) != 0) {
        snprintf(message, size, "This disc image has no readable file list. It may be damaged, or a music CD.");
        return PC_DISC_BAD;
    }
    if (!boot_name(boot, sizeof boot)) {
        snprintf(message, size, "This is a disc image, but not of a PlayStation game.");
        return PC_DISC_BAD;
    }
    if (strcmp(boot, GAME_EXE) != 0) {
        const char* region = strncmp(boot, "SLP", 3) == 0 || strncmp(boot, "SCP", 3) == 0 ? "a Japanese"
            : strncmp(boot, "SLE", 3) == 0 || strncmp(boot, "SCE", 3) == 0               ? "a European"
                                                                                         : "another";
        snprintf(message, size, "This is %s PlayStation disc (%s). The port needs %s.", region, boot, GAME_NAME);
        return PC_DISC_BAD;
    }
    whole = (uint32_t)pvd[80] | (uint32_t)pvd[81] << 8 | (uint32_t)pvd[82] << 16 | (uint32_t)pvd[83] << 24;
    if (sectors < (long long)whole) {
        snprintf(message, size, "This is the right game, but the file is incomplete: %lld MB of %lld MB. Copy the disc again.",
            sectors * RAW >> 20, (long long)whole * RAW >> 20);
        return PC_DISC_BAD;
    }
    if (!pc_iso_find(GAME_EXE, &lba, &bytes) || bytes == 0 || bytes > (4u << 20)
        || (exe = malloc(bytes)) == NULL) {
        snprintf(message, size, "The game's program is missing from this disc image. Copy the disc again.");
        return PC_DISC_BAD;
    }
    if (pc_iso_read(lba, bytes, 0, exe, bytes)) {
        crc = ~crc_add(crc, exe, bytes);
    }
    free(exe);
    if (crc != EXE_CRC) {
        snprintf(message, size, "This is Vagrant Story, but its program was changed (a translation or another patch?). "
                                "The game may show errors or crash with it.");
        return PC_DISC_UNSURE;
    }
    snprintf(message, size, "%s.", GAME_NAME);
    return PC_DISC_GOOD;
}

int pc_disc_check(const char* path, char* image, int imageSize, char* message, int messageSize)
{
    static const unsigned char sync[12] = { 0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0 };
    unsigned char head[RAW * 17] = { 0 };
    struct stat st;
    FILE* f;
    const char* packed;
    size_t got, size = (size_t)messageSize;
    int result;

    crc_init();
    image[0] = '\0';
    if (stat(path, &st) != 0) {
        snprintf(message, size, "This file cannot be found. Is its drive connected?");
        return PC_DISC_BAD;
    }
    if (S_ISDIR(st.st_mode)) {
        int extracted, n = from_folder(path, image, imageSize, &extracted);
        if (n != 1) {
            image[0] = '\0';
            snprintf(message, size, n > 1 ? "This folder holds several disc images. Choose the one of Vagrant Story."
                    : extracted ? "This folder holds files taken out of the disc. The port reads the disc itself, with its "
                                  "sound and movies: choose the whole disc image (.bin or .cue)."
                                : "There is no disc image (.bin) in this folder.");
            return PC_DISC_BAD;
        }
    } else if (has_ext(path, ".cue")) {
        if (!from_cue(path, image, imageSize)) {
            snprintf(message, size, "This .cue file does not name a disc image. Choose the .bin file itself.");
            return PC_DISC_BAD;
        }
    } else if (snprintf(image, (size_t)imageSize, "%s", path) >= imageSize) {
        snprintf(message, size, "This path is too long for the port.");
        return PC_DISC_BAD;
    }
    if (stat(image, &st) != 0 || !S_ISREG(st.st_mode)) {
        const char* name = strrchr(image, '/');
        snprintf(message, size, "The .cue file names \"%.200s\", which is not next to it. Choose the .bin file itself.",
            name != NULL ? name + 1 : image);
        return PC_DISC_BAD;
    }
    f = fopen(image, "rb");
    if (f == NULL) {
        snprintf(message, size, "This file cannot be opened: you may not have the right to read it.");
        return PC_DISC_BAD;
    }
    got = fread(head, 1, sizeof head, f);
    fclose(f);
    packed = packed_as(head);
    if (packed != NULL) {
        snprintf(message, size, "This is %s. The port needs the disc image inside: unpack or convert it to .bin and .cue first.",
            packed);
        return PC_DISC_BAD;
    }
    if (got == sizeof head && memcmp(head + PVD * 2048 + 1, "CD001", 5) == 0) {
        snprintf(message, size, "This .iso file has only the disc's data, without its sound sectors. "
                                "Copy the disc as .bin and .cue (raw, 2352 bytes per sector).");
        return PC_DISC_BAD;
    }
    if (got != sizeof head || memcmp(head, sync, sizeof sync) != 0) {
        snprintf(message, size, "This is not a disc image the port can read. It needs a raw .bin (2352 bytes per sector), "
                                "alone or with its .cue.");
        return PC_DISC_BAD;
    }
    if (st.st_size % RAW != 0) {
        snprintf(message, size, "This disc image is cut off or damaged: its size is wrong (%lld bytes). "
                                "Copy it or the disc again.", (long long)st.st_size);
        return PC_DISC_BAD;
    }
    if (!pc_cd_open(image)) {
        snprintf(message, size, "This file cannot be read.");
        return PC_DISC_BAD;
    }
    if (image[0] != '/') { /* kept in the settings: must not depend on the current folder */
        char* full = realpath(image, NULL);
        if (full != NULL && strlen(full) < (size_t)imageSize) {
            strcpy(image, full);
        }
        free(full);
    }
    result = check_contents((long long)st.st_size / RAW, message, size);
    pc_cd_close();
    return result;
}

int pc_disc_verify(const char* image, volatile int* percent, volatile int* stop)
{
    enum { CHUNK = 1 << 20 };
    struct stat st;
    unsigned char* buf = malloc(CHUNK);
    FILE* f = fopen(image, "rb");
    uint32_t crc = 0xFFFFFFFFu;
    long long done = 0;
    int ok = buf != NULL && f != NULL && fstat(fileno(f), &st) == 0 && st.st_size > 0;
    while (ok && done < st.st_size) {
        size_t n = fread(buf, 1, CHUNK, f);
        if (n == 0 || *stop) {
            ok = 0;
            break;
        }
        crc = crc_add(crc, buf, n);
        done += (long long)n;
        *percent = (int)(done * 100 / st.st_size);
    }
    if (f != NULL) {
        fclose(f);
    }
    free(buf);
    return !ok ? -1 : ~crc == IMAGE_CRC;
}
