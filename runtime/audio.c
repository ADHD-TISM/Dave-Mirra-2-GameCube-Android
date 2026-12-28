/* Host audio: the AI DMA buffers (big-endian s16, right then left, as the AX OUTPUT writes
   them) go to an SDL3 audio stream at the DMA rate. --volume 0-10 scales them;
   --wav PATH also records what was played. */
#include <SDL3/SDL.h>
#include <stdio.h>
#include <string.h>
#include "rt.h"

uint64_t audio_frames;
int audio_volume = 2;   /* 0-10; default 2 (20%) */
const char *wav_path;
static SDL_AudioStream *stream;
static int stream_rate, failed;
static FILE *wav;
static uint32_t wav_bytes;

static void wav_header(int rate) {
    uint8_t h[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0};
    uint32_t r = (uint32_t)rate, br = r * 4, sz = wav_bytes;
    memcpy(h + 24, &r, 4); memcpy(h + 28, &br, 4);
    h[32] = 4; h[34] = 16;
    memcpy(h + 36, "data", 4); memcpy(h + 40, &sz, 4);
    uint32_t riff = sz + 36; memcpy(h + 4, &riff, 4);
    fseek(wav, 0, SEEK_SET); fwrite(h, 1, 44, wav); fseek(wav, 0, SEEK_END);
}

void audio_close(void) { if (wav) { wav_header(stream_rate ? stream_rate : 48000); fclose(wav); wav = NULL; } }

void audio_push(const uint8_t *be, uint32_t bytes, int rate) {
    audio_frames += bytes / 4;
    if (failed) return;
    if (!stream || rate != stream_rate) {
        if (!stream && !SDL_InitSubSystem(SDL_INIT_AUDIO)) { logf_("audio: %s\n", SDL_GetError()); failed = 1; return; }
        if (stream) SDL_DestroyAudioStream(stream);
        SDL_AudioSpec spec = {SDL_AUDIO_S16LE, 2, rate};
        stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
        if (!stream) { logf_("audio: no device: %s\n", SDL_GetError()); failed = 1; return; }
        SDL_ResumeAudioStreamDevice(stream);
        stream_rate = rate;
        if (wav_path && !wav) { wav = fopen(wav_path, "wb"); if (wav) wav_header(rate); }
    }
    static int16_t buf[4096];
    uint32_t frames = bytes / 4;
    if (frames > 2048) frames = 2048;
    for (uint32_t i = 0; i < frames; i++) {
        int16_t r = (int16_t)(be[4 * i] << 8 | be[4 * i + 1]), l = (int16_t)(be[4 * i + 2] << 8 | be[4 * i + 3]);
        buf[2 * i] = (int16_t)(l * audio_volume / 10);
        buf[2 * i + 1] = (int16_t)(r * audio_volume / 10);
    }
    /* keep latency bounded: drop a buffer if more than 120 ms are already queued */
    if (SDL_GetAudioStreamQueued(stream) < rate * 4 * 120 / 1000) SDL_PutAudioStreamData(stream, buf, (int)frames * 4);
    if (wav) { fwrite(buf, 4, frames, wav); wav_bytes += frames * 4; }
}
