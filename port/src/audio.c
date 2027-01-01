/* Audio output: sends the SPU mix to the sound card (SDL3) and, for tests,
 * to a WAV file (--dump-audio).
 *
 * Samples are produced on the game thread (spu_mix.c) and queued on an SDL
 * audio stream, which plays them from its own thread. No locking is needed:
 * SDL's stream is thread-safe and nothing else is shared.
 */
#include "pc_state.h"
#include "pc_audio.h"
#include "pc_platform.h"
#include "pc_times.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SAMPLE_RATE   44100
/* What waits to be played is the sound's delay behind the picture. It starts
 * with CUSHION of silence (and again when it ran dry) and never grows past
 * MAX: after a stall the game makes the sound it missed at once, and what
 * does not fit is dropped. Within that, steady(): the least of each second is
 * kept near CUSHION, by playing up to 0.5 % faster or slower. */
#define CUSHION_MS    25
#define MAX_QUEUED_MS 70
#define BYTES_PER_MS     (SAMPLE_RATE * 4 / 1000)

static PC_HOST SDL_AudioStream* stream;
static PC_HOST FILE* wav;
static PC_HOST uint32_t wavFrames;
static PC_HOST uint32_t wavFramesAtHeader; /* header last rewritten at this count */

static void prefill_silence(int ms)
{
    static const int16_t zeros[2 * 441] = { 0 };
    int frames = SAMPLE_RATE * ms / 1000;
    while (frames > 0) {
        int n = frames > 441 ? 441 : frames;
        SDL_PutAudioStreamData(stream, zeros, n * 4);
        frames -= n;
    }
}

void pc_audio_flush(void)
{
    if (stream != NULL) {
        SDL_ClearAudioStream(stream);
        prefill_silence(CUSHION_MS);
    }
}

int pc_audio_open(void)
{
    SDL_AudioSpec spec;
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        pc_log("audio: SDL audio unavailable: %s", SDL_GetError());
        return 0;
    }
    spec.format = SDL_AUDIO_S16;
    spec.channels = 2;
    spec.freq = SAMPLE_RATE;
    stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    if (stream == NULL) {
        pc_log("audio: cannot open the audio device: %s", SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        return 0;
    }
    prefill_silence(CUSHION_MS);
    if (SDL_getenv("VS_AUDIO_MUTE") != NULL) { /* QA: the real device's pace, unheard */
        SDL_SetAudioStreamGain(stream, 0.0f);
    }
    SDL_ResumeAudioStreamDevice(stream);
    pc_log("audio: %s output", SDL_GetCurrentAudioDriver());
    return 1;
}

static void put_le32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* 44-byte header of a 16-bit stereo PCM WAV file with `frames` frames. */
static void wav_header(uint8_t h[44], uint32_t frames)
{
    uint32_t bytes = frames * 4;
    memcpy(h, "RIFF", 4);
    put_le32(h + 4, 36 + bytes);
    memcpy(h + 8, "WAVEfmt ", 8);
    put_le32(h + 16, 16);
    put_le32(h + 20, 1 | (2u << 16));    /* PCM, 2 channels */
    put_le32(h + 24, SAMPLE_RATE);
    put_le32(h + 28, SAMPLE_RATE * 4);   /* bytes per second */
    put_le32(h + 32, 4 | (16u << 16));   /* block align 4, 16 bits */
    memcpy(h + 36, "data", 4);
    put_le32(h + 40, bytes);
}

int pc_audio_dump_open(const char* path)
{
    uint8_t h[44];
    wav = fopen(path, "wb");
    if (wav == NULL) {
        pc_log("audio: cannot write %s", path);
        return 0;
    }
    wav_header(h, 0);
    if (fwrite(h, 1, sizeof h, wav) != sizeof h) {
        pc_log("audio: cannot write %s", path);
        fclose(wav);
        wav = NULL;
        return 0;
    }
    return 1;
}

unsigned long pc_audio_dump_frames(void) { return wavFrames; }

static void steady(int queuedMs, int count)
{
    static PC_HOST int least = MAX_QUEUED_MS, pushed;
    float off;
    least = queuedMs < least ? queuedMs : least;
    pushed += count;
    if (pushed < SAMPLE_RATE) {
        return;
    }
    off = (float)(least - CUSHION_MS) / 5000.0f; /* all of it in 5 s */
    off = off > 0.005f ? 0.005f : off < -0.005f ? -0.005f : off;
    SDL_SetAudioStreamFrequencyRatio(stream, abs(least - CUSHION_MS) < 4 ? 1.0f : 1.0f + off);
    least = MAX_QUEUED_MS;
    pushed = 0;
}

void pc_audio_push(const int16_t* frames, int count)
{
    if (count <= 0 || pc_state_trying) {
        return;
    }
    if (stream != NULL) {
        int queued = SDL_GetAudioStreamQueued(stream);
        int room;
        pc_times_audio(queued / BYTES_PER_MS, count);
        steady(queued / BYTES_PER_MS, count);
        if (queued == 0) {
            prefill_silence(CUSHION_MS); /* underrun: rebuild the cushion */
            queued = CUSHION_MS * BYTES_PER_MS;
        }
        room = (MAX_QUEUED_MS * BYTES_PER_MS - queued) / 4;
        if (room > 0) {
            SDL_PutAudioStreamData(stream, frames, (count < room ? count : room) * 4);
        }
    }
    /* 2 GiB cap (about 3 h): ftell/fseek use a 32-bit long in this build. */
    if (wav != NULL && wavFrames < 0x1FFF0000u - (uint32_t)count) {
        /* Little-endian host (x86), so the samples are written as is. */
        wavFrames += (uint32_t)fwrite(frames, 4, (size_t)count, wav);
        /* Keep the header valid about once a second, so the file is usable
         * even if the game crashes or is killed. */
        if (wavFrames - wavFramesAtHeader >= SAMPLE_RATE) {
            uint8_t h[44];
            long end = ftell(wav);
            wav_header(h, wavFrames);
            if (end >= 0 && fseek(wav, 0, SEEK_SET) == 0) {
                fwrite(h, 1, sizeof h, wav);
                fseek(wav, end, SEEK_SET);
            }
            wavFramesAtHeader = wavFrames;
        }
    }
}

void pc_audio_close(void)
{
    if (wav != NULL) {
        uint8_t h[44];
        wav_header(h, wavFrames);
        if (fseek(wav, 0, SEEK_SET) == 0) {
            fwrite(h, 1, sizeof h, wav);
        }
        fclose(wav);
        wav = NULL;
    }
    if (stream != NULL) {
        SDL_DestroyAudioStream(stream);
        stream = NULL;
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }
}
