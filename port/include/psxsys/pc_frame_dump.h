/* Frame dump to image files (port/src/frame_dump.c). */
#pragma once

/* Enables dumping every `every`-th displayed frame, from frame `first` on,
 * into directory `dir` (which must exist). Returns 1 on success. */
int pc_frame_dump_init(const char* dir, int every, long first);

/* 1 if displayed frame `index` (0 = the first) will be dumped. */
int pc_frame_dump_wanted(long index);

/* Called once per displayed frame. */
void pc_frame_dump_frame(void);

/* Writes the whole VRAM as a PPM image. Returns 1 on success. */
int pc_vram_dump(const char* path);
