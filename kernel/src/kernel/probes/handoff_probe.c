/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/poll.h>
#include <sys/select.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#define JOBS 10
#define DURATION_NS INT64_C(6000000000)
static uint64_t frequency;
static atomic_int ready, go;
static atomic_int done[JOBS];
static int results[JOBS], errors[JOBS];
static int64_t durations[JOBS];
static int futex_word;
static const char *names[JOBS] = {
    "nanosleep_relative", "monotonic_absolute", "boottime_absolute",
    "futex_relative", "futex_absolute", "poll", "epoll", "select",
    "timerfd_relative", "timerfd_absolute"
};

static uint64_t counter(void)
{
    uint64_t value;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(value));
    return value;
}

static int64_t elapsed(uint64_t start)
{
    return (int64_t)((unsigned __int128)(counter() - start) * 1000000000 / frequency);
}

static int64_t now(clockid_t clock, int direct)
{
    struct timespec ts;
    int result = direct ? syscall(SYS_clock_gettime, clock, &ts) : clock_gettime(clock, &ts);
    if (result) { perror("clock_gettime"); exit(2); }
    return (int64_t)ts.tv_sec * INT64_C(1000000000) + ts.tv_nsec;
}

static struct timespec timestamp(int64_t value)
{
    return (struct timespec){ value / 1000000000, value % 1000000000 };
}

static int command(const char *text)
{
    int fd = open("/dev/madeinheaven", O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t result = write(fd, text, strlen(text));
    int error = errno;
    close(fd);
    errno = error;
    return result == (ssize_t)strlen(text) ? 0 : -1;
}

static void *waiter(void *argument)
{
    int index = (int)(intptr_t)argument;
    int fd = -1;
    if (index == 6) fd = epoll_create1(EPOLL_CLOEXEC);
    if (index >= 8) fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&go)) sched_yield();
    uint64_t start = counter();
    struct timespec relative = timestamp(DURATION_NS);
    struct timespec absolute = timestamp(now(index == 2 ? CLOCK_BOOTTIME : CLOCK_MONOTONIC, 0) + DURATION_NS);
    errno = 0;
    switch (index) {
    case 0: results[index] = nanosleep(&relative, NULL); break;
    case 1: case 2:
        results[index] = clock_nanosleep(index == 2 ? CLOCK_BOOTTIME : CLOCK_MONOTONIC,
                                         TIMER_ABSTIME, &absolute, NULL);
        break;
    case 3:
        results[index] = syscall(SYS_futex, &futex_word, FUTEX_WAIT_PRIVATE, 0, &relative, NULL, 0);
        break;
    case 4:
        results[index] = syscall(SYS_futex, &futex_word, FUTEX_WAIT_BITSET_PRIVATE, 0,
                                  &absolute, NULL, FUTEX_BITSET_MATCH_ANY);
        break;
    case 5: results[index] = poll(NULL, 0, DURATION_NS / 1000000); break;
    case 6: {
        struct epoll_event event;
        results[index] = epoll_wait(fd, &event, 1, DURATION_NS / 1000000);
        break;
    }
    case 7: {
        struct timeval timeout = { DURATION_NS / 1000000000, 0 };
        results[index] = select(0, NULL, NULL, NULL, &timeout);
        break;
    }
    default: {
        struct itimerspec timer = { .it_value = index == 9 ? absolute : relative };
        uint64_t ticks = 0;
        if (timerfd_settime(fd, index == 9 ? TFD_TIMER_ABSTIME : 0, &timer, NULL))
            results[index] = -2;
        else results[index] = read(fd, &ticks, sizeof(ticks)) == sizeof(ticks) && ticks == 1 ? 0 : -1;
        break;
    }
    }
    errors[index] = errno;
    durations[index] = elapsed(start);
    if (fd >= 0) close(fd);
    atomic_store(&done[index], 1);
    return NULL;
}

int main(int argc, char **argv)
{
    pthread_t workers[JOBS];
    const clockid_t clocks[] = { CLOCK_MONOTONIC, CLOCK_BOOTTIME, CLOCK_MONOTONIC_RAW,
                                CLOCK_MONOTONIC_COARSE, CLOCK_REALTIME, CLOCK_REALTIME_COARSE };
    int64_t previous[6][2], first[6], step_max = 0, real_error = 0;
    uint64_t samples = 0, regressions = 0;
    int failures = 0, applied = 0, action_result = -1, action_error = 0;
    if (argc != 3 || (strcmp(argv[1], "handoff") && strcmp(argv[1], "unload"))) return 2;
    int gain_ms = atoi(argv[2]);
    setvbuf(stdout, NULL, _IOLBF, 0);
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    if (!frequency || command("rate 1 1")) { perror("prepare"); return 2; }
    int layout_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    struct itimerspec layout_timer = { .it_value.tv_sec = 1, .it_interval.tv_sec = 1 };
    if (layout_fd < 0 || timerfd_settime(layout_fd, 0, &layout_timer, NULL) ||
        timerfd_gettime(layout_fd, &layout_timer)) return 2;
    close(layout_fd);
    if (gain_ms) {
        if (command(gain_ms > 0 ? "rate 2 1" : "rate 0 1")) return 2;
        uint64_t gain_start = counter();
        while (elapsed(gain_start) < llabs((long long)gain_ms) * 1000000) sched_yield();
        if (command("rate 1 1")) return 2;
    }
    for (int i = 0; i < JOBS; i++)
        if (pthread_create(&workers[i], NULL, waiter, (void *)(intptr_t)i)) return 2;
    while (atomic_load(&ready) != JOBS) sched_yield();
    for (int i = 0; i < 6; i++) {
        first[i] = now(clocks[i], 0);
        for (int j = 0; j < 2; j++) previous[i][j] = now(clocks[i], j);
    }
    uint64_t start = counter();
    atomic_store(&go, 1);
    printf("probe_start mode=%s gain_ms=%d duration_ns=%" PRId64 "\n", argv[1], gain_ms, DURATION_NS);
    while (elapsed(start) < INT64_C(10000000000)) {
        for (int i = 0; i < 6; i++) {
            for (int direct = 0; direct < 2; direct++) {
                int64_t value = now(clocks[i], direct);
                int64_t step = value - previous[i][direct];
                if (step < 0) {
                    if (regressions < 16)
                        printf("regression clock=%d direct=%d delta_ns=%" PRId64 "\n", clocks[i], direct, step);
                    regressions++;
                }
                if (i < 4 && step > step_max) step_max = step;
                previous[i][direct] = value;
                samples++;
            }
        }
        if (!applied && elapsed(start) >= INT64_C(2000000000)) {
            errno = 0;
            action_result = !strcmp(argv[1], "unload") ?
                syscall(SYS_delete_module, "madeinheaven", O_NONBLOCK) : command("handoff");
            action_error = errno;
            applied = 1;
            printf("action_result=%d errno=%d physical_ns=%" PRId64 "\n", action_result, action_error, elapsed(start));
        }
        int completed = 0;
        for (int i = 0; i < JOBS; i++) completed += atomic_load(&done[i]);
        if (completed == JOBS && elapsed(start) > INT64_C(7500000000)) break;
        sched_yield();
    }
    int64_t duration = elapsed(start);
    for (int i = 0; i < 6; i++) {
        int64_t delta = now(clocks[i], 0) - first[i];
        int64_t error = delta - duration;
        printf("clock=%d delta_ns=%" PRId64 " physical_ns=%" PRId64 " error_ns=%" PRId64 "\n",
               clocks[i], delta, duration, error);
        if (llabs(error) > 50000000) failures++;
        if (i == 4) real_error = error;
    }
    for (int i = 0; i < JOBS; i++) {
        int completed = atomic_load(&done[i]);
        int expected_result = i == 3 || i == 4 ? -1 : 0;
        int good = completed && results[i] == expected_result &&
            (!(i == 3 || i == 4) || errors[i] == ETIMEDOUT) &&
            llabs(durations[i] - DURATION_NS) < 500000000;
        printf("wait=%s completed=%d result=%d errno=%d physical_ns=%" PRId64 " check=%s\n",
               names[i], completed, results[i], errors[i], durations[i], good ? "PASS" : "FAIL");
        failures += !good;
    }
    failures += !applied || action_result != 0 || regressions != 0;
    printf("handoff_probe=%s failures=%d samples=%" PRIu64 " regressions=%" PRIu64
           " max_step_ns=%" PRId64 " realtime_error_ns=%" PRId64 "\n",
           failures ? "FAIL" : "PASS", failures, samples, regressions, step_max, real_error);
    return failures ? 1 : 0;
}
