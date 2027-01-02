/* What each picture costs (pc_times.h). */
#define _POSIX_C_SOURCE 200809L
#include "pc_times.h"
#include "pc_platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

PC_HOST int pc_times_on;
PC_HOST int64_t pc_times_waited;
static PC_HOST FILE* out;

static long long now(clockid_t clock)
{
    struct timespec t;
    clock_gettime(clock, &t);
    return (long long)t.tv_sec * 1000000000 + t.tv_nsec;
}

int pc_times_open(const char* path)
{
    out = fopen(path, "w");
    pc_times_on = out != NULL;
    if (pc_times_on) { /* kept in memory: a write can wait half a second for a busy disk */
        enum { ROOM = 64 << 20 };
        setvbuf(out, malloc(ROOM), _IOFBF, ROOM);
    }
    return pc_times_on;
}

void pc_times_between(long frame)
{
    if (pc_times_on) {
        fprintf(out, "B %ld %lld\n", frame, now(CLOCK_MONOTONIC));
    }
}

void pc_times_picture(long frame)
{
    if (pc_times_on) {
        fprintf(out, "P %ld %lld %lld %lld\n", frame, now(CLOCK_MONOTONIC), (long long)pc_times_waited,
            now(CLOCK_PROCESS_CPUTIME_ID));
    }
}

void pc_times_audio(int queuedMs, int frames)
{
    if (pc_times_on) {
        fprintf(out, "A %lld %d %d\n", now(CLOCK_MONOTONIC), queuedMs, frames);
    }
}

void pc_times_tick(int64_t lateNs)
{
    if (pc_times_on) {
        fprintf(out, "T %lld\n", (long long)lateNs);
    }
}

void pc_times_gpu(const int64_t* parts, int batches, int passes)
{
    fputc('G', out);
    for (int i = 0; i < PC_TIME_PARTS; ++i) {
        fprintf(out, " %lld", (long long)parts[i]);
    }
    fprintf(out, " %d %d\n", batches, passes);
}
