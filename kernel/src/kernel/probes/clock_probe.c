#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define CLOCK_COUNT 7
#define TOLERANCE_NS INT64_C(20000000)

static const clockid_t clocks[CLOCK_COUNT] = {
    CLOCK_REALTIME, CLOCK_MONOTONIC, CLOCK_BOOTTIME, CLOCK_MONOTONIC_RAW,
    CLOCK_REALTIME_COARSE, CLOCK_MONOTONIC_COARSE, CLOCK_TAI
};
static const char *names[CLOCK_COUNT] = {
    "realtime", "monotonic", "boottime", "raw", "realtime_coarse",
    "monotonic_coarse", "tai"
};
static int control_fd = -1;

static int64_t read_clock(clockid_t clock, int raw_syscall)
{
    struct timespec value;
    int result = raw_syscall ? syscall(SYS_clock_gettime, clock, &value)
                             : clock_gettime(clock, &value);
    if (result || value.tv_sec < 0 || value.tv_sec >= INT64_MAX / 1000000000 ||
        value.tv_nsec < 0 || value.tv_nsec >= 1000000000) {
        fprintf(stderr, "invalid_clock=%d syscall=%d errno=%d\n",
                clock, raw_syscall, errno);
        return -1;
    }
    return (int64_t)value.tv_sec * 1000000000 + value.tv_nsec;
}

static uint64_t counter(void)
{
    uint64_t value;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(value));
    return value;
}

static int control(const char *command)
{
    size_t length = strlen(command);
    ssize_t result;

    do {
        result = write(control_fd, command, length);
    } while (result < 0 && errno == EINTR);
    if (result != (ssize_t)length) {
        perror("madeinheaven control");
        return -1;
    }
    return 0;
}

static void restore(void)
{
    if (control_fd >= 0) {
        control("reset\n");
        close(control_fd);
        control_fd = -1;
    }
}

static void wait_half_second(void)
{
    struct timespec wait = {.tv_sec = 0, .tv_nsec = 500000000};

    while (syscall(SYS_nanosleep, &wait, &wait) < 0 && errno == EINTR) {}
}

static int snapshot(const char *phase, int sample, int64_t values[CLOCK_COUNT][2],
                    int64_t anchor, int numerator, int denominator)
{
    int64_t mono = read_clock(CLOCK_MONOTONIC, 1);
    int64_t expected = anchor ? (mono - anchor) * (numerator - denominator) /
                               denominator : 0;

    if (mono < 0)
        return -1;
    for (int i = 0; i < CLOCK_COUNT; ++i) {
        int64_t gap, error;

        values[i][0] = read_clock(clocks[i], 0);
        values[i][1] = read_clock(clocks[i], 1);
        if (values[i][0] < 0 || values[i][1] < 0)
            return -1;
        gap = values[i][0] - values[i][1];
        printf("phase=%s sample=%d clock=%s libc_abs_ns=%" PRId64
               " syscall_abs_ns=%" PRId64 " difference_ns=%" PRId64
               " expected_difference_ns=%" PRId64 "\n", phase, sample, names[i],
               values[i][0], values[i][1], gap, expected);
        error = gap - expected;
        if (error < -TOLERANCE_NS || error > TOLERANCE_NS) {
            fprintf(stderr, "absolute_check_failed clock=%s error_ns=%" PRId64 "\n",
                    names[i], error);
            return -1;
        }
    }
    fflush(stdout);
    return 0;
}

int main(int argc, char **argv)
{
    int64_t start[CLOCK_COUNT][2], values[CLOCK_COUNT][2], anchor = 0;
    uint64_t frequency, first, last;
    int samples = argc > 1 ? atoi(argv[1]) : 5;
    int numerator = argc == 4 ? atoi(argv[2]) : 1;
    int denominator = argc == 4 ? atoi(argv[3]) : 1;
    char command[64];
    int result = 1;

    if ((argc != 1 && argc != 2 && argc != 4) || samples < 1 || samples > 120 ||
        numerator < 1 || denominator < 1 || numerator > 64 || denominator > 64 ||
        numerator * 2 < denominator || numerator > denominator * 2 ||
        (argc == 4 && samples > 8)) {
        fprintf(stderr, "usage: clock_probe [samples] [numerator denominator]\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    atexit(restore);
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    printf("counter_frequency=%" PRIu64 "\n", frequency);
    if (snapshot("baseline", -1, start, 0, 1, 1))
        return 1;
    if (argc == 4) {
        control_fd = open("/dev/madeinheaven", O_WRONLY | O_CLOEXEC);
        if (control_fd < 0) {
            perror("open madeinheaven");
            return 1;
        }
        anchor = read_clock(CLOCK_MONOTONIC, 1);
        snprintf(command, sizeof(command), "rate %d %d\n", numerator, denominator);
        if (control(command))
            return 1;
        printf("rate_enabled=%d/%d anchor_ns=%" PRId64 "\n", numerator, denominator,
               anchor);
    }
    first = counter();
    if (snapshot("started", -1, start, anchor, numerator, denominator))
        goto done;
    for (int n = 0; n < samples; ++n) {
        wait_half_second();
        last = counter();
        if (snapshot("sample", n, values, anchor, numerator, denominator))
            goto done;
        printf("sample=%d physical_ns=%" PRIu64, n,
               (last - first) * 1000000000 / frequency);
        for (int i = 0; i < CLOCK_COUNT; ++i)
            for (int j = 0; j < 2; ++j)
                printf(" %s_%s_ns=%" PRId64, names[i],
                       j ? "syscall" : "libc", values[i][j] - start[i][j]);
        putchar('\n');
    }
    result = 0;
done:
    if (control_fd >= 0) {
        if (control("reset\n"))
            result = 1;
        else
            printf("rate_reset=1\n");
        close(control_fd);
        control_fd = -1;
        wait_half_second();
        if (snapshot("restored", -1, values, 0, 1, 1))
            result = 1;
    }
    printf("probe_result=%s\n", result ? "FAIL" : "PASS");
    return result;
}
