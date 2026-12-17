#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int control = -1, failures;
static uint64_t frequency;
static atomic_bool finished;
static volatile sig_atomic_t stopped;
static const clockid_t clocks[] = {
    CLOCK_MONOTONIC, CLOCK_BOOTTIME, CLOCK_MONOTONIC_RAW, CLOCK_MONOTONIC_COARSE
};
static uint64_t regressions, samples;

static uint64_t ticks(void)
{
    uint64_t value;
#if defined(__aarch64__)
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(value));
#elif defined(__arm__)
    __asm__ volatile("isb; mrrc p15, 1, %Q0, %R0, c14" : "=r"(value));
#else
#error Hardware-counter probe requires ARM or AArch64
#endif
    return value;
}

static int64_t physical_ns(uint64_t start)
{
    return (ticks() - start) * UINT64_C(1000000000) / frequency;
}

static int64_t clock_ns(clockid_t clock, int raw)
{
    struct timespec value;
    int result = raw ? syscall(SYS_clock_gettime, clock, &value) :
                       clock_gettime(clock, &value);
    if (result) {
        perror("clock_gettime");
        exit(2);
    }
    return (int64_t)value.tv_sec * INT64_C(1000000000) + value.tv_nsec;
}

static void check(const char *name, int pass)
{
    printf("check=%s result=%s\n", name, pass ? "PASS" : "FAIL");
    failures += !pass;
}

static int command(const char *text)
{
    ssize_t result;
    do { result = write(control, text, strlen(text)); }
    while (result < 0 && errno == EINTR);
    if (result == (ssize_t)strlen(text))
        return 0;
    perror(text);
    failures++;
    return -1;
}

static void finish(void)
{
    if (control >= 0) {
        command("rate 1 1\n");
        close(control);
        control = -1;
    }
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

static void pause_physical(int milliseconds)
{
    uint64_t start = ticks();
    while (!stopped && physical_ns(start) < (int64_t)milliseconds * 1000000)
        sched_yield();
}

static int read_status(char *text, size_t size)
{
    int fd = open("/dev/madeinheaven", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t result = read(fd, text, size - 1);
    close(fd);
    if (result <= 0)
        return -1;
    text[result] = 0;
    return 0;
}

static int64_t offset(void)
{
    char text[4096];
    if (read_status(text, sizeof(text)))
        exit(2);
    const char *value = strstr(text, "\noffset_ns=");
    if (!value)
        exit(2);
    return strtoll(value + strlen("\noffset_ns="), NULL, 10);
}

static void *monitor(void *unused)
{
    int64_t last[sizeof(clocks) / sizeof(clocks[0])][2];
    (void)unused;
    for (unsigned i = 0; i < sizeof(clocks) / sizeof(clocks[0]); i++)
        for (int raw = 0; raw < 2; raw++)
            last[i][raw] = clock_ns(clocks[i], raw);
    while (!atomic_load(&finished) && !stopped) {
        for (unsigned i = 0; i < sizeof(clocks) / sizeof(clocks[0]); i++) {
            for (int raw = 0; raw < 2; raw++) {
                int64_t value = clock_ns(clocks[i], raw);
                if (value < last[i][raw]) {
                    if (regressions < 16)
                        printf("regression clock=%d raw=%d before=%" PRId64
                               " after=%" PRId64 " delta=%" PRId64 "\n",
                               clocks[i], raw, last[i][raw], value, value - last[i][raw]);
                    regressions++;
                }
                last[i][raw] = value;
                samples++;
            }
        }
        sched_yield();
    }
    return NULL;
}

static void restore_check(const char *text)
{
    char status[4096];
    uint64_t start = ticks();
    int64_t before_offset = offset();
    int64_t before = clock_ns(CLOCK_MONOTONIC, 0);
    if (command(text))
        return;
    int64_t after = clock_ns(CLOCK_MONOTONIC, 0);
    int64_t after_offset = offset();
    int64_t tolerance = physical_ns(start) * 2 + 1000000;
    printf("restore_command=%s before_offset=%" PRId64 " after_offset=%" PRId64
           " delta=%" PRId64 "\n", text, before_offset, after_offset, after - before);
    check("restore_no_backwards", after >= before);
    check("restore_preserves_offset", llabs(after_offset - before_offset) <= tolerance);
    check("restore_one", !read_status(status, sizeof(status)) &&
          strstr(status, "\nrate=1/1\n") && strstr(status, "\nrecovering=0\n"));
}

static void reject_negative(void)
{
    const char *commands[] = {"rate -1 1\n", "rate -9223372036854775808 1\n"};
    for (unsigned i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        errno = 0;
        ssize_t result = write(control, commands[i], strlen(commands[i]));
        int error = errno;
        printf("negative result=%zd errno=%d\n", result, error);
        check("negative_rejected", result == -1 && error == EINVAL);
    }
}

int main(void)
{
    pthread_t watcher;
    char status[4096];
    setvbuf(stdout, NULL, _IOLBF, 0);
#if defined(__aarch64__)
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
#else
    uint32_t value;
    __asm__ volatile("mrc p15, 0, %0, c14, c0, 0" : "=r"(value));
    frequency = value;
#endif
    if (!frequency || read_status(status, sizeof(status)) ||
        !strstr(status, "restore_policy=rate1_preserve_offset\n"))
        return 2;
    control = open("/dev/madeinheaven", O_WRONLY | O_CLOEXEC);
    if (control < 0)
        return 2;
    atexit(finish);
    struct sigaction action = {.sa_handler = stop_signal};
    sigemptyset(&action.sa_mask);
    sigaction(SIGALRM, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    struct itimerval alarm = {.it_value.tv_sec = 20};
    if (setitimer(ITIMER_REAL, &alarm, NULL) || pthread_create(&watcher, NULL, monitor, NULL))
        return 2;
    reject_negative();
    if (!command("rate 2 1\n")) pause_physical(250);
    restore_check("restore\n");
    restore_check("reset\n");
    if (!command("rate 1 100\n")) pause_physical(500);
    restore_check("restore\n");
    restore_check("reset\n");
    if (!command("rate 0 1\n")) {
        int64_t before = clock_ns(CLOCK_MONOTONIC, 0);
        pause_physical(100);
        check("zero_freezes_monotonic", clock_ns(CLOCK_MONOTONIC, 0) == before);
    }
    restore_check("restore\n");
    for (unsigned i = 0; i < 80 && !stopped; i++) {
        if (command(i % 2 ? "rate 1 10\n" : "rate 3 1\n")) break;
        if (command(i % 2 ? "restore\n" : "reset\n")) break;
    }
    command("rate 1 1\n");
    pause_physical(50);
    atomic_store(&finished, 1);
    pthread_join(watcher, NULL);
    check("runtime_regressions_zero", regressions == 0);
    check("physical_watchdog_clear", !stopped);
    check("calendar_not_changed_by_restore", !read_status(status, sizeof(status)) &&
          strstr(status, "\nwallclock_real=1\n"));
    printf("samples=%" PRIu64 " regressions=%" PRIu64 "\n%s", samples, regressions, status);
    printf("control_probe=%s failures=%d end_policy=rate1_preserve_offset\n",
           failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
