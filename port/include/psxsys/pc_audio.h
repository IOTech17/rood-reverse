/* Audio output (port/src/audio.c). */
#pragma once
#include <stdint.h>

/* Opens the sound card. Returns 0 if unavailable (the game stays silent). */
int pc_audio_open(void);

/* Also writes everything played into a 16-bit stereo 44.1 kHz WAV file. */
int pc_audio_dump_open(const char* path);

/* Queues `count` stereo frames (interleaved left/right). */
void pc_audio_push(const int16_t* frames, int count);

/* Drops the queued sound (after a save state load) and restarts with the
 * usual short silence. */
void pc_audio_flush(void);

/* Flushes the WAV file and closes the device. */
void pc_audio_close(void);

/* Stereo frames written to the --dump-audio file so far (0 without one):
 * lets test tools match a dumped video frame to its place in the audio. */
unsigned long pc_audio_dump_frames(void);
