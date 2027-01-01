/* CD-ROM layer (port/src/cd.c): the user's raw disc image behind PsyQ libds. */
#pragma once

/* Opens a raw MODE2/2352 single-track image. Returns 1 on success. */
int  pc_cd_open(const char* path);
void pc_cd_close(void);

/* Reads the 2048 data bytes of sector `lba` into `out`. Returns 1 on success. */
int pc_cd_read_sector(int lba, void* out);

/* Delivers pending CD interrupts (command complete, data ready). Called once
 * per emulated vertical blank by the timing layer. */
void pc_cd_pump(void);

/* --fast-loading: files do not wait for the drive's speed. */
extern int pc_cd_fast;

/* Delivers the movie-stream sectors due by the host clock (150/s). */
void pc_cd_stream_poll(void);

/* 1 while a movie stream (DsRead2) is being read. */
int pc_cd_is_streaming(void);
