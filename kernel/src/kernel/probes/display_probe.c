// SPDX-License-Identifier: GPL-2.0
#include <android/choreographer.h>
#include <android/looper.h>
#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>
#include <time.h>

static volatile sig_atomic_t done;
static AChoreographer *choreographer;
static uint64_t ticks_first, ticks_last, frequency;
static int64_t frames_first, frames_last, previous_frame;
static unsigned int callbacks, regressions;

static uint64_t physical_ticks(void)
{
    uint64_t value;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(value));
    return value;
}

static int64_t monotonic_ns(void)
{
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value))
        return -1;
    return (int64_t)value.tv_sec * INT64_C(1000000000) + value.tv_nsec;
}

static void alarm_handler(int value)
{
    (void)value;
    done = 1;
}

static void frame_callback(int64_t time, void *data)
{
    uint64_t ticks = physical_ticks();
    (void)data;
    if (!callbacks) {
        ticks_first = ticks;
        frames_first = time;
    } else if (time < previous_frame) {
        regressions++;
    }
    previous_frame = frames_last = time;
    ticks_last = ticks;
    callbacks++;
    if (!done)
        AChoreographer_postFrameCallback64(choreographer, frame_callback, NULL);
}

int main(int argc, char **argv)
{
    unsigned int seconds = argc > 1 ? (unsigned int)strtoul(argv[1], NULL, 10) : 4;
    struct sigaction action = {0};
    struct itimerval timer = {0};
    int64_t virtual_first, virtual_last;
    uint64_t start, end;
    double physical, callback_physical;

    if (!seconds || seconds > 60)
        return 2;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    if (!ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS))
        return 3;
    choreographer = AChoreographer_getInstance();
    if (!choreographer)
        return 4;
    action.sa_handler = alarm_handler;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGALRM, &action, NULL))
        return 5;
    timer.it_value.tv_sec = seconds;
    if (setitimer(ITIMER_REAL, &timer, NULL))
        return 6;
    virtual_first = monotonic_ns();
    start = physical_ticks();
    AChoreographer_postFrameCallback64(choreographer, frame_callback, NULL);
    while (!done)
        ALooper_pollOnce(10, NULL, NULL, NULL);
    end = physical_ticks();
    virtual_last = monotonic_ns();
    physical = (double)(end - start) / (double)frequency;
    callback_physical = (double)(ticks_last - ticks_first) / (double)frequency;
    printf("callbacks=%u physical_seconds=%.6f virtual_seconds=%.6f rate=%.6f\n",
           callbacks, physical, (double)(virtual_last - virtual_first) / 1e9,
           (double)(virtual_last - virtual_first) / 1e9 / physical);
    printf("callback_physical_seconds=%.6f callback_hz=%.3f frame_time_seconds=%.6f "
           "frame_rate_ratio=%.6f regressions=%u\n",
           callback_physical,
           callbacks > 1 && callback_physical > 0 ? (callbacks - 1) / callback_physical : 0,
           (double)(frames_last - frames_first) / 1e9,
           callback_physical > 0 ? (double)(frames_last - frames_first) / 1e9 / callback_physical : 0,
           regressions);
    return callbacks > 1 && !regressions ? 0 : 1;
}
