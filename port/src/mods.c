/* Mod files (pc_mods.h): a folder whose files replace the disc's files of
 * the same path (MAP/MAP009.MPD), so new or edited rooms load in the game.
 * A mod holds only its own files: the rest still comes from the player's
 * disc.
 *
 * Each mod file is matched to its disc file once, at startup (its first
 * sector and size, from the ISO 9660 directory). The game reads files by
 * their first sector: pc_mod_size and pc_mod_read answer for that sector.
 */
#include "pc_iso9660.h"
#include "pc_mods.h"
#include "pc_platform.h"
#include "pc_state.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define MAX_MOD_FILES 512

typedef struct {
    uint32_t lba, discSize;
    uint32_t size;
    char disc[64];   /* MAP/MAP009.MPD */
    char path[1024]; /* the mod's file */
} ModFile;

static PC_HOST ModFile* files;
static PC_HOST int fileCount;

static void scan(const char* root, const char* rel)
{
    char dirPath[1024];
    DIR* d;
    struct dirent* e;
    snprintf(dirPath, sizeof dirPath, "%s%s%s", root, *rel ? "/" : "", rel);
    d = opendir(dirPath);
    if (d == NULL) {
        return;
    }
    while ((e = readdir(d)) != NULL && fileCount < MAX_MOD_FILES) {
        char sub[256], full[1024];
        struct stat st;
        if (e->d_name[0] == '.') {
            continue;
        }
        snprintf(sub, sizeof sub, "%s%s%s", rel, *rel ? "/" : "", e->d_name);
        snprintf(full, sizeof full, "%s/%s", root, sub);
        if (stat(full, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            scan(root, sub);
        } else if (S_ISREG(st.st_mode)) {
            ModFile* m = &files[fileCount];
            if (!pc_iso_find(sub, &m->lba, &m->discSize)) {
                pc_log("mod: %s is not a file of the disc, ignored", sub);
                continue;
            }
            m->size = (uint32_t)st.st_size;
            snprintf(m->disc, sizeof m->disc, "%s", sub);
            snprintf(m->path, sizeof m->path, "%s", full);
            pc_log("mod: %s replaces the disc's (%u -> %u bytes)", sub, m->discSize, m->size);
            ++fileCount;
        }
    }
    closedir(d);
}

int pc_mods_open(const char* dir)
{
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        pc_log("mod: %s is not a folder", dir);
        return 0;
    }
    if (files == NULL) {
        files = calloc(MAX_MOD_FILES, sizeof *files);
        if (files == NULL) {
            return 0;
        }
    }
    scan(dir, "");
    return 1;
}

int pc_mods_reopen(const char* dir)
{
    fileCount = 0;
    return dir == NULL || pc_mods_open(dir);
}

static PC_HOST int reloadWanted;
static PC_HOST char reloadDir[1024];
static PC_HOST int reloadHasDir;

void pc_room_reload_request(const char* modDir)
{
    reloadHasDir = modDir != NULL;
    snprintf(reloadDir, sizeof reloadDir, "%s", modDir != NULL ? modDir : "");
    reloadWanted = 1;
}

int pc_room_reload_take(void)
{
    if (!reloadWanted || pc_state_trying) {
        return 0;
    }
    reloadWanted = 0;
    pc_mods_reopen(reloadHasDir ? reloadDir : NULL);
    pc_log("mod: reloading the room with %s", reloadHasDir ? reloadDir : "no mod");
    return 1;
}

static const ModFile* find(uint32_t lba)
{
    int i;
    for (i = 0; i < fileCount; ++i) {
        if (files[i].lba == lba) {
            return &files[i];
        }
    }
    return NULL;
}

/* QA (VS_MOD_LOG=1): the disc name of a room file the game loads. */
static void log_room_file(uint32_t lba)
{
    int n;
    for (n = 0; n < 1000; ++n) {
        char name[32];
        uint32_t l, size;
        snprintf(name, sizeof name, "MAP/MAP%03d.MPD", n);
        if (pc_iso_find(name, &l, &size) && l == lba) {
            pc_log("mod: the game loads %s (%u bytes)", name, size);
            return;
        }
    }
    pc_log("mod: the game loads the file at sector %u", lba);
}

int pc_mod_size(uint32_t lba)
{
    const ModFile* m = find(lba);
    if (getenv("VS_MOD_LOG") != NULL) {
        log_room_file(lba);
    }
    return m != NULL ? (int)m->size : -1;
}

int pc_mod_read(uint32_t lba, void* out, uint32_t capacity)
{
    const ModFile* m = find(lba);
    FILE* f;
    size_t got;
    if (m == NULL || m->size > capacity) {
        return 0;
    }
    f = fopen(m->path, "rb");
    if (f == NULL) {
        pc_log("mod: cannot read %s", m->path);
        return 0;
    }
    got = fread(out, 1, m->size, f);
    fclose(f);
    if (got != m->size) {
        pc_log("mod: %s: short read", m->path);
        return 0;
    }
    pc_log("mod: %s loaded from the mod", m->disc);
    return 1;
}

int pc_disc_extract(const char* discPath, const char* out)
{
    uint32_t lba, size;
    void* data;
    FILE* f;
    int ok;
    if (!pc_iso_find(discPath, &lba, &size)) {
        fprintf(stderr, "--disc-extract: %s is not on the disc\n", discPath);
        return 0;
    }
    data = malloc(size ? size : 1);
    if (data == NULL || !pc_iso_read(lba, size, 0, data, size)) {
        free(data);
        return 0;
    }
    pc_make_parent_dirs(out);
    f = fopen(out, "wb");
    ok = f != NULL && fwrite(data, 1, size, f) == size;
    if (f != NULL) {
        fclose(f);
    }
    free(data);
    if (ok) {
        printf("%s: %u bytes -> %s\n", discPath, size, out);
    }
    return ok;
}
