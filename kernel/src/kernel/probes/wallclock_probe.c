// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static uint64_t frequency;
static int control = -1, failures;

static uint64_t ticks(void)
{
    uint64_t value;
#if defined(__aarch64__)
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(value));
#else
    __asm__ volatile("isb; mrrc p15, 1, %Q0, %R0, c14" : "=r"(value));
#endif
    return value;
}

static int64_t elapsed(uint64_t start)
{
    return (ticks() - start) * UINT64_C(1000000000) / frequency;
}

static int64_t clock_ns(int clock, int raw)
{
    struct timespec value;
    int result = raw ? syscall(SYS_clock_gettime, clock, &value) :
                       clock_gettime(clock, &value);
    if (result) { perror("clock_gettime"); exit(2); }
    return (int64_t)value.tv_sec * 1000000000 + value.tv_nsec;
}

static int command(const char *text)
{
    if (write(control, text, strlen(text)) == (ssize_t)strlen(text)) return 0;
    perror("wallclock command");
    return -1;
}

static void restore(void)
{
    if (control >= 0) {
        command("wallclock on\n");
        close(control);
    }
}

static void sample(const char *phase, int real, int num, int den)
{
    const int clocks[] = {CLOCK_REALTIME, CLOCK_REALTIME_COARSE, CLOCK_TAI,
        CLOCK_MONOTONIC, CLOCK_MONOTONIC_COARSE, CLOCK_MONOTONIC_RAW, CLOCK_BOOTTIME};
    int64_t before[7], after[7];
    uint64_t start;
    struct timeval tv;
    for (unsigned int i = 0; i < 7; i++) before[i] = clock_ns(clocks[i], 0);
    start = ticks();
    while (elapsed(start) < 500000000) sched_yield();
    int64_t physical = elapsed(start);
    for (unsigned int i = 0; i < 7; i++) after[i] = clock_ns(clocks[i], 0);
    for (unsigned int i = 0; i < 7; i++) {
        int64_t expected = real && i < 3 ? physical : physical * num / den;
        int64_t actual = after[i] - before[i];
        int64_t gap = clock_ns(clocks[i], 0) - clock_ns(clocks[i], 1);
        int pass = llabs(actual - expected) < 25000000 && llabs(gap) < 20000000;
        printf("phase=%s clock=%d physical_ns=%" PRId64 " delta_ns=%" PRId64
               " expected_ns=%" PRId64 " libc_syscall_gap_ns=%" PRId64 " check=%s\n",
               phase, clocks[i], physical, actual, expected, gap, pass ? "PASS" : "FAIL");
        failures += !pass;
    }
    int result = gettimeofday(&tv, NULL);
    int64_t gap = (int64_t)tv.tv_sec * 1000000000 + tv.tv_usec * 1000 -
                  clock_ns(CLOCK_REALTIME, 1);
    int pass = !result && llabs(gap) < 20000000;
    printf("phase=%s gettimeofday_gap_ns=%" PRId64 " check=%s\n",
           phase, gap, pass ? "PASS" : "FAIL");
    failures += !pass;
}

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    int num = atoi(argv[1]), den = atoi(argv[2]);
    if (num <= 0 || den <= 0 || num > 100 || den > 100) return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
#if defined(__aarch64__)
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
#else
    uint32_t hz;
    __asm__ volatile("mrc p15, 0, %0, c14, c0, 0" : "=r"(hz));
    frequency = hz;
#endif
    char status[3072], rate[64];
    int fd = open("/dev/madeinheaven", O_RDONLY | O_CLOEXEC);
    ssize_t count = fd < 0 ? -1 : read(fd, status, sizeof(status) - 1);
    if (fd >= 0) close(fd);
    if (count <= 0) return 2;
    status[count] = 0;
    snprintf(rate, sizeof(rate), "rate=%d/%d\n", num, den);
    if (!strstr(status, "wallclock_real=1\n") || !strstr(status, rate)) {
        fprintf(stderr, "required real wallclock and requested rate not active\n");
        return 2;
    }
    control = open("/dev/madeinheaven", O_WRONLY | O_CLOEXEC);
    if (control < 0) return 2;
    atexit(restore);
    int64_t wall_before = clock_ns(CLOCK_REALTIME, 0);
    int64_t mono_before = clock_ns(CLOCK_MONOTONIC, 0);
    uint64_t start = ticks();
    sample("default-on", 1, num, den);
    if (command("wallclock off\n")) return 2;
    sample("off", 0, num, den);
    if (command("wallclock on\n")) return 2;
    sample("restored-on", 1, num, den);
    int64_t physical = elapsed(start);
    int64_t wall_delta = clock_ns(CLOCK_REALTIME, 0) - wall_before;
    int64_t mono_delta = clock_ns(CLOCK_MONOTONIC, 0) - mono_before;
    int pass = llabs(wall_delta - physical) < 25000000 &&
               llabs(mono_delta - physical * num / den) < 25000000;
    printf("switches physical_ns=%" PRId64 " realtime_delta_ns=%" PRId64
           " monotonic_delta_ns=%" PRId64 " check=%s\n", physical,
           wall_delta, mono_delta, pass ? "PASS" : "FAIL");
    failures += !pass;
    printf("wallclock_probe=%s failures=%d end_policy=wallclock_on_preserve_rate\n",
           failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
