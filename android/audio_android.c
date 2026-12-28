/* Android audio: the AI DMA buffers go to an AAudio stream (what audio.c does with SDL on PC).
   Big-endian s16, right then left, as the AX OUTPUT writes them. Writes never block: if more
   than ~120 ms are queued the buffer is dropped. */
#include <aaudio/AAudio.h>
#include <string.h>
#include "rt.h"

uint64_t audio_frames;
int audio_volume = 2;          /* 0-10, as on PC (default 20%) */
const char *wav_path;          /* not on the phone */
static AAudioStream *st;
static int st_rate, failed;
static volatile int paused;

void audio_close(void) { if (st) { AAudioStream_requestStop(st); AAudioStream_close(st); st = NULL; } }
void android_audio_pause(int on) {
    paused = on;
    if (st) { if (on) AAudioStream_requestPause(st); else AAudioStream_requestStart(st); }
}

static int open_stream(int rate) {
    AAudioStreamBuilder *b;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return 0;
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, 2);
    AAudioStreamBuilder_setSampleRate(b, rate);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    aaudio_result_t r = AAudioStreamBuilder_openStream(b, &st);
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK) { logf_("audio: AAudio open failed: %s\n", AAudio_convertResultToText(r)); st = NULL; return 0; }
    AAudioStream_setBufferSizeInFrames(st, AAudioStream_getFramesPerBurst(st) * 4);
    AAudioStream_requestStart(st);
    st_rate = rate;
    return 1;
}

void audio_push(const uint8_t *be, uint32_t bytes, int rate) {
    audio_frames += bytes / 4;
    if (failed || paused) return;
    if (!st || rate != st_rate) { audio_close(); if (!open_stream(rate)) { failed = 1; return; } }
    static int16_t buf[4096];
    uint32_t frames = bytes / 4;
    if (frames > 2048) frames = 2048;
    for (uint32_t i = 0; i < frames; i++) {
        int16_t r = (int16_t)(be[4 * i] << 8 | be[4 * i + 1]), l = (int16_t)(be[4 * i + 2] << 8 | be[4 * i + 3]);
        buf[2 * i] = (int16_t)(l * audio_volume / 10);
        buf[2 * i + 1] = (int16_t)(r * audio_volume / 10);
    }
    int64_t queued = AAudioStream_getFramesWritten(st) - AAudioStream_getFramesRead(st);
    if (queued > rate * 120 / 1000) return;
    AAudioStream_write(st, buf, (int32_t)frames, 0);
}
