/* ISO 9660 file lookup on the user's disc image (port/src/iso9660.c). */
#pragma once
#include <stdint.h>

/* Finds "DIR/FILE.EXT" (case-insensitive, no ";1"). Returns 1 and the file's
 * first sector and byte size on success. */
int pc_iso_find(const char* path, uint32_t* lba, uint32_t* size);

/* Reads `len` bytes at `offset` of a file found with pc_iso_find. Fails
 * (returns 0) if the range is not entirely inside the file. */
int pc_iso_read(uint32_t fileLba, uint32_t fileSize, uint32_t offset, void* out, uint32_t len);
