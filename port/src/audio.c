/* Audio output: sends the SPU mix to the sound card (SDL3) and, for tests,
 * to a WAV file (--dump-audio).
 *
 * Samples are produced on the game thread (spu_mix.c) and queued on an SDL
 * audio stream, which plays them from its own thread. No locking is needed:
 * SDL's stream is thread-safe and nothing else is shared.
 */
#include "pc_audio.h"
#include "pc_platform.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <string.h>

#define SAMPLE_RATE   44100
#define MAX_QUEUED_MS 120 /* drop audio rather than let latency grow */

static SDL_AudioStream* stream;
static FILE* wav;
static uint32_t wavFrames;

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
    fwrite(h, 1, sizeof h, wav);
    return 1;
}

void pc_audio_push(const int16_t* frames, int count)
{
    if (count <= 0) {
        return;
    }
    if (stream != NULL) {
        int queuedMs = SDL_GetAudioStreamQueued(stream) / 4 * 1000 / SAMPLE_RATE;
        if (queuedMs < MAX_QUEUED_MS) {
            SDL_PutAudioStreamData(stream, frames, count * 4);
        }
    }
    if (wav != NULL) {
        /* Little-endian host (x86), so the samples are written as is. */
        wavFrames += (uint32_t)fwrite(frames, 4, (size_t)count, wav);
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
