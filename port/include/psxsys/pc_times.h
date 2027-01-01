/* --times FILE: what each picture costs (port/tools/bench.py reads it).
 * "P frame wall waited cpu": when it was shown, and since the start: the
 * time slept at the game's own pace and the processor time, in ns.
 * "G draw blur copy upload picture batches passes": the graphics card's time
 * for one picture's commands by part, in ns, a few pictures later. */
#ifndef PC_TIMES_H
#define PC_TIMES_H

#include <stdint.h>

enum { PC_TIME_DRAW, PC_TIME_BLUR, PC_TIME_COPY, PC_TIME_UPLOAD, PC_TIME_PICTURE, PC_TIME_PARTS };

extern int pc_times_on;
extern int64_t pc_times_waited;
int pc_times_open(const char* path);
void pc_times_picture(long frame);
void pc_times_between(long frame); /* an in-between picture is shown */
/* "A time queued frames": sound pushed, and the ms of it waiting to be played.
 * "T late": a tick of the sound driver, and by how much it came too late, ns. */
void pc_times_audio(int queuedMs, int frames);
void pc_times_tick(int64_t lateNs);
void pc_times_gpu(const int64_t* parts, int batches, int passes);

#endif
