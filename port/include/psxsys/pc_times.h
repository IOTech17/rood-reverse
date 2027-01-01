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
void pc_times_gpu(const int64_t* parts, int batches, int passes);

#endif
