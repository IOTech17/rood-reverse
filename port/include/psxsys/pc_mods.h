/* Mod files (port/src/mods.c): --mod DIR, whose files replace the disc's
 * files of the same path (DIR/MAP/MAP009.MPD for MAP/MAP009.MPD). */
#pragma once
#include <stdint.h>

/* Matches the folder's files to the disc's; 0 if it is not a folder. */
int pc_mods_open(const char* dir);

/* Forgets the mod files and matches dir's again (NULL: no mod): the
 * editor's Room builder after a build. Files load as rooms are entered. */
int pc_mods_reopen(const char* dir);

/* A room reload asked for (pc_room_reload_request): taken once, by the
 * game's main loop while Ashley is free to move (146C.c, PLATFORM_PC),
 * which warps him to his own tile of the same zone: the zone and room
 * files are read again, with the mod files as they are now. */
void pc_room_reload_request(const char* modDir);
int pc_room_reload_take(void);

/* The game reads a disc file by its first sector: the size of the mod file
 * that replaces it, or -1 if none does. */
int pc_mod_size(uint32_t lba);

/* Reads that mod file into out (capacity bytes); 0 if none or too big. */
int pc_mod_read(uint32_t lba, void* out, uint32_t capacity);

/* --disc-extract PATH OUT: copies a file of the player's disc. */
int pc_disc_extract(const char* discPath, const char* out);
