/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <aaudio/AAudio.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint64_t frequency;

static uint64_t physical_ns(void)
{
    uint64_t counter;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(counter));
    return (unsigned __int128)counter * 1000000000 / frequency;
}

static int64_t virtual_ns(void)
{
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value)) return -1;
    return (int64_t)value.tv_sec * 1000000000 + value.tv_nsec;
}

int main(int argc, char **argv)
{
    int target = argc >= 2 ? atoi(argv[1]) : 24000;
    bool fast = argc == 3 && !strcmp(argv[2], "fast");
    if (argc > 3 || (argc == 3 && !fast)) return 2;
    if (target <= 0 || target > 480000) return 2;
    setvbuf(stdout, NULL, _IONBF, 0);
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    AAudioStreamBuilder *builder = NULL;
    AAudioStream *stream = NULL;
    aaudio_result_t result = AAudio_createStreamBuilder(&builder);
    if (result) goto finish;
    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(builder, fast ? AAUDIO_PERFORMANCE_MODE_LOW_LATENCY :
                                                         AAUDIO_PERFORMANCE_MODE_NONE);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setChannelCount(builder, 2);
    AAudioStreamBuilder_setSampleRate(builder, 48000);
    result = AAudioStreamBuilder_openStream(builder, &stream);
    AAudioStreamBuilder_delete(builder);
    if (result) goto finish;
    if (AAudioStream_getFormat(stream) != AAUDIO_FORMAT_PCM_FLOAT ||
        AAudioStream_getChannelCount(stream) != 2 || AAudioStream_getSampleRate(stream) != 48000) {
        result = AAUDIO_ERROR_INVALID_FORMAT; goto finish;
    }
    printf("format=float rate=%d channels=%d burst=%d buffer=%d performance=%d\n",
           AAudioStream_getSampleRate(stream), AAudioStream_getChannelCount(stream),
           AAudioStream_getFramesPerBurst(stream), AAudioStream_getBufferSizeInFrames(stream),
           AAudioStream_getPerformanceMode(stream));
    uint64_t start = physical_ns();
    int64_t virtual_start = virtual_ns();
    int source = 0;
    int prime = AAudioStream_getFramesPerBurst(stream) * 2;
    int capacity = AAudioStream_getBufferSizeInFrames(stream);
    if (prime > capacity) prime = capacity;
    if (prime > target) prime = target;
    bool started = false;
    unsigned timestamp_count = 0, timestamp_regressions = 0, startup_zero = 0, startup_stale = 0;
    int initial_xruns = AAudioStream_getXRunCount(stream), first_timestamp_xruns = -1;
    int observed_xruns = initial_xruns;
    int64_t first_frame = -1, first_stamp = -1, last_frame = -1, last_stamp = -1;
    float samples[240 * 2];
    while (source < target) {
        int count = target - source;
        if (count > 240) count = 240;
        if (!started && count > prime - source) count = prime - source;
        for (int i = 0; i < count; i++) {
            float value = .1f * sinf((source + i) * (2.f * 3.14159265358979323846f / 48.f));
            samples[2 * i] = samples[2 * i + 1] = value;
        }
        int accepted = 0;
        while (accepted < count) {
            result = AAudioStream_write(stream, samples + 2 * accepted, count - accepted,
                                        INT64_C(1000000000));
            if (result < 0) goto finish;
            accepted += result;
            if (physical_ns() - start > UINT64_C(30000000000)) {
                result = AAUDIO_ERROR_TIMEOUT; goto finish;
            }
        }
        source += count;
        int xruns = AAudioStream_getXRunCount(stream);
        if (xruns != observed_xruns) {
            printf("xrun_change=%d->%d source_frames=%d physical_ms=%.3f virtual_ms=%.3f\n",
                   observed_xruns, xruns, source, (physical_ns() - start) / 1000000.,
                   (virtual_ns() - virtual_start) / 1000000.);
            observed_xruns = xruns;
        }
        if (!started && source >= prime) {
            result = AAudioStream_requestStart(stream);
            if (result) goto finish;
            started = true;
        }
        int64_t frame, stamp;
        if (started && !AAudioStream_getTimestamp(stream, CLOCK_MONOTONIC, &frame, &stamp) &&
            frame >= 0 && stamp > 0 && stamp != last_stamp) {
            if (!frame && !timestamp_count) { startup_zero++; continue; }
            if (stamp < virtual_start && !timestamp_count) { startup_stale++; continue; }
            if (timestamp_count && (frame < last_frame || stamp < last_stamp))
                timestamp_regressions++;
            if (!timestamp_count) {
                first_frame = frame; first_stamp = stamp;
                first_timestamp_xruns = AAudioStream_getXRunCount(stream);
            }
            last_frame = frame; last_stamp = stamp; timestamp_count++;
        }
    }
    while (AAudioStream_getFramesRead(stream) < source) {
        if (physical_ns() - start > UINT64_C(30000000000)) {
            result = AAUDIO_ERROR_TIMEOUT; goto finish;
        }
        usleep(1000);
    }
    int64_t frame = -1, stamp = -1;
    aaudio_result_t timestamp_result = AAudioStream_getTimestamp(stream, CLOCK_MONOTONIC,
                                                               &frame, &stamp);
    printf("source_frames=%d written=%" PRId64 " read=%" PRId64 " xruns=%d\n"
           "physical_ms=%.3f virtual_ms=%.3f\n"
           "timestamp_result=%d timestamp_frame=%" PRId64 " timestamp_ns=%" PRId64 "\n"
           "timestamp_samples=%u regressions=%u first_frame=%" PRId64
           " first_ns=%" PRId64 " last_frame=%" PRId64 " last_ns=%" PRId64 "\n"
           "startup_zero_timestamps=%u startup_stale_timestamps=%u"
           " xruns_initial=%d xruns_first_timestamp=%d\n",
           source, AAudioStream_getFramesWritten(stream), AAudioStream_getFramesRead(stream),
           AAudioStream_getXRunCount(stream), (physical_ns() - start) / 1000000.,
           (virtual_ns() - virtual_start) / 1000000., timestamp_result, frame, stamp,
           timestamp_count, timestamp_regressions, first_frame, first_stamp, last_frame, last_stamp,
           startup_zero, startup_stale, initial_xruns, first_timestamp_xruns);
    result = AAUDIO_OK;
finish:
    if (stream) {
        AAudioStream_requestStop(stream);
        AAudioStream_close(stream);
    }
    printf("audio_output_probe=%s result=%d (%s)\n", result ? "FAIL" : "PASS", result,
           AAudio_convertResultToText(result));
    return result ? 1 : 0;
}
