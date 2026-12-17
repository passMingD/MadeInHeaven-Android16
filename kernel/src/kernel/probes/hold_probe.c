#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timex.h>
#include <time.h>
#include <unistd.h>

static int control = -1;
static uint64_t frequency;
static volatile sig_atomic_t stopped;
static int failures;
static int mapping_active;

static uint64_t counter(void)
{
    uint64_t value;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(value));
    return value;
}

static int64_t elapsed(uint64_t start)
{
    return (int64_t)((counter() - start) * UINT64_C(1000000000) / frequency);
}

static int64_t now(clockid_t clock)
{
    struct timespec value;
    if (clock_gettime(clock, &value)) {
        perror("clock_gettime");
        exit(2);
    }
    return (int64_t)value.tv_sec * INT64_C(1000000000) + value.tv_nsec;
}

static int command(const char *text)
{
    size_t size = strlen(text);
    ssize_t result;
    do {
        result = write(control, text, size);
    } while (result < 0 && errno == EINTR);
    if (result != (ssize_t)size) {
        perror("madeinheaven command");
        return -1;
    }
    return 0;
}

static void stop_signal(int number)
{
    int saved = errno;
    stopped = number;
    if (control >= 0) {
        ssize_t result = write(control, "rate 1 1\n", 9);
        (void)result;
    }
    errno = saved;
}

static void finish(void)
{
    if (control >= 0) {
        command("rate 1 1\n");
        close(control);
        control = -1;
    }
}

static int status(int print)
{
    char text[2048];
    int fd = open("/dev/madeinheaven", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t count = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (count <= 0)
        return -1;
    text[count] = 0;
    if (print)
        printf("status_begin\n%sstatus_end\n", text);
    mapping_active = strstr(text, "\nactive=1\n") != NULL;
    return strstr(text, "time_write_guard=0\n") ? 0 : -1;
}

static void guard_check(int active)
{
    /* Every requested adjustment is invalid even if a hook fails. */
    struct timespec invalid_time = {.tv_sec = -1};
    struct timeval invalid_tv = {.tv_sec = -1, .tv_usec = 1000000};
    struct timex invalid_adjust = {.modes = ADJ_TICK, .tick = -1};
    int results[4], errors[4];
    const char *names[] = {"clock_settime", "settimeofday", "adjtimex", "clock_adjtime"};
    errno = 0;
    results[0] = syscall(SYS_clock_settime, CLOCK_REALTIME, &invalid_time);
    errors[0] = errno;
    errno = 0;
    results[1] = syscall(SYS_settimeofday, &invalid_tv, NULL);
    errors[1] = errno;
    errno = 0;
    results[2] = syscall(SYS_adjtimex, &invalid_adjust);
    errors[2] = errno;
    errno = 0;
    results[3] = syscall(SYS_clock_adjtime, CLOCK_REALTIME, &invalid_adjust);
    errors[3] = errno;
    for (unsigned int i = 0; i < 4; i++) {
        int pass = results[i] == -1 && errors[i] == EINVAL;
        printf("guard=%s active=%d result=%d errno=%d check=%s\n",
               names[i], active, results[i], errors[i], pass ? "PASS" : "FAIL");
        failures += !pass;
    }
}

int main(int argc, char **argv)
{
    if (argc != 3 && argc != 4)
        return 2;
    int rate = atoi(argv[1]);
    int seconds = atoi(argv[2]);
    int denominator = argc == 4 ? atoi(argv[3]) : 1;
    if (rate < 1 || rate > 100 || denominator < 1 || denominator > 64 ||
        seconds < 1 || seconds > 600)
        return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    if (!frequency || status(1))
        return 2;
    struct sigaction action = {.sa_handler = stop_signal};
    sigemptyset(&action.sa_mask);
    sigaction(SIGALRM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGHUP, &action, NULL);
    control = open("/dev/madeinheaven", O_WRONLY | O_CLOEXEC);
    if (control < 0)
        return 2;
    atexit(finish);
    guard_check(mapping_active);
    if (failures)
        return 1;
    struct itimerval alarm_value = {.it_value.tv_sec = seconds + 2};
    if (setitimer(ITIMER_REAL, &alarm_value, NULL))
        return 2;
    char text[64];
    snprintf(text, sizeof(text), "rate %d %d\n", rate, denominator);
    uint64_t start = counter();
    int64_t virtual_start = now(CLOCK_MONOTONIC);
    int64_t real_start = now(CLOCK_REALTIME);
    if (command(text))
        return 2;
    if (status(0))
        return 2;
    guard_check(mapping_active);
    if (failures)
        return 1;
    int64_t previous = virtual_start;
    int64_t next_report = 0;
    int64_t regressions = 0;
    const clockid_t monitored[] = {CLOCK_MONOTONIC_COARSE, CLOCK_REALTIME_COARSE,
                                  CLOCK_BOOTTIME, CLOCK_MONOTONIC_RAW};
    int64_t last[4];
    for (unsigned int i = 0; i < 4; i++)
        last[i] = now(monitored[i]);
    while (!stopped && elapsed(start) < (int64_t)seconds * 1000000000) {
        int64_t value = now(CLOCK_MONOTONIC);
        if (value < previous)
            regressions++;
        previous = value;
        for (unsigned int i = 0; i < 4; i++) {
            int64_t sample = now(monitored[i]);
            if (sample < last[i]) {
                printf("regression clock=%d previous=%" PRId64 " current=%" PRId64 "\n",
                       monitored[i], last[i], sample);
                regressions++;
            }
            last[i] = sample;
        }
        if (regressions)
            break;
        int64_t physical = elapsed(start);
        if (physical >= next_report) {
            printf("sample physical_ns=%" PRId64 " virtual_ns=%" PRId64
                   " realtime_delta_ns=%" PRId64 " regressions=%" PRId64 "\n",
                   physical, value - virtual_start, now(CLOCK_REALTIME) - real_start,
                   regressions);
            next_report += 1000000000;
        }
        int64_t pause_ns = INT64_C(10000000) * rate / denominator;
        struct timespec pause = {.tv_sec = pause_ns / 1000000000,
                                 .tv_nsec = pause_ns % 1000000000};
        syscall(SYS_nanosleep, &pause, NULL);
    }
    int64_t physical = elapsed(start);
    int64_t virtual_end = now(CLOCK_MONOTONIC);
    if (command("rate 1 1\n"))
        failures++;
    struct itimerval disarm = {0};
    setitimer(ITIMER_REAL, &disarm, NULL);
    int64_t after_stop = now(CLOCK_MONOTONIC);
    regressions += after_stop < virtual_end;
    for (unsigned int i = 0; i < 4; i++)
        regressions += now(monitored[i]) < last[i];
    int64_t expected = physical * rate / denominator;
    int pass = !stopped && !regressions &&
               llabs(virtual_end - virtual_start - expected) < expected / 20 + 20000000;
    failures += !pass;
    printf("hold rate=%d/%d physical_ns=%" PRId64 " virtual_ns=%" PRId64
           " signal=%d regressions=%" PRId64 " check=%s\n",
           rate, denominator, physical, virtual_end - virtual_start, stopped, regressions,
           pass ? "PASS" : "FAIL");
    status(1);
    printf("hold_probe=%s failures=%d end_policy=rate1_preserve_offset\n",
           failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
