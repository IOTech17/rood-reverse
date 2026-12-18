/* Movie streaming (port/src/stream.c), fed by the CD layer. */
#pragma once

/* 1 if a ring is set and has room for another frame. */
int pc_stream_wants_data(void);

/* Hands one sector (2048 data bytes) read in streaming mode to the
 * assembler. Returns 0 if the ring is full and the sector must be delivered
 * again later (the drive waits), 1 if it was consumed. */
int pc_stream_sector(int lba, const unsigned char* data, int isVideo);
