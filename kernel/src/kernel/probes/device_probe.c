#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static uint64_t frequency;
static int control = -1, failures;
static int wallclock_real;
static volatile sig_atomic_t expired;

static uint64_t counter(void)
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
    return (counter() - start) * UINT64_C(1000000000) / frequency;
}

static int64_t clock_ns(int clock)
{
    struct timespec value;
    if (clock_gettime(clock, &value)) {
        perror("clock_gettime");
        exit(2);
    }
    return (int64_t)value.tv_sec * 1000000000 + value.tv_nsec;
}

static struct timespec timestamp(int64_t value)
{
    return (struct timespec){.tv_sec = value / 1000000000, .tv_nsec = value % 1000000000};
}

static int64_t ns(struct timespec value)
{
    return (int64_t)value.tv_sec * 1000000000 + value.tv_nsec;
}

static void check(const char *name, int pass, int64_t actual, int64_t expected)
{
    printf("test=%s actual=%" PRId64 " expected=%" PRId64 " check=%s\n",
           name, actual, expected, pass ? "PASS" : "FAIL");
    failures += !pass;
}

static int rate(int numerator, int denominator)
{
    char text[64];
    int length = snprintf(text, sizeof(text), "rate %d %d\n", numerator, denominator);
    if (write(control, text, length) != length) {
        perror("rate");
        return -1;
    }
    return 0;
}

static void stop(int signal_number)
{
    expired = signal_number;
    if (control >= 0) {
        ssize_t ignored = write(control, "rate 1 1\n", 9);
        (void)ignored;
    }
}

static void finish(void)
{
    if (control >= 0) {
        rate(1, 1);
        close(control);
        control = -1;
    }
}

static int timer_probe(int clock, int numerator, int denominator)
{
    int fd = timerfd_create(clock, TFD_CLOEXEC);
    struct itimerspec timer = {0}, value = {0}, old = {0};
    uint64_t ticks, started;
    char name[80];
    if (fd < 0) {
        perror("timerfd_create");
        return 1;
    }
    char fdinfo_path[64], fdinfo_text[512];
    snprintf(fdinfo_path, sizeof(fdinfo_path), "/proc/self/fdinfo/%d", fd);
    int info = open(fdinfo_path, O_RDONLY | O_CLOEXEC);
    if (info < 0 || read(info, fdinfo_text, sizeof(fdinfo_text)) <= 0) {
        perror("timerfd fdinfo");
        if (info >= 0) close(info);
        close(fd);
        return 1;
    }
    close(info);
    int clock_get = clock == CLOCK_REALTIME_ALARM ? CLOCK_REALTIME :
                    clock == CLOCK_BOOTTIME_ALARM ? CLOCK_BOOTTIME : clock;
    timer.it_value = timestamp(clock_ns(clock_get) + 200000000);
    timer.it_interval = timestamp(100000000);
    started = counter();
    int result = timerfd_settime(fd, TFD_TIMER_ABSTIME, &timer, NULL);
    if (!result)
        result = timerfd_gettime(fd, &value);
    snprintf(name, sizeof(name), "timerfd-%d-gettime", clock);
    check(name, !result && ns(value.it_value) > 0 && ns(value.it_value) <= 200000000 &&
                llabs(ns(value.it_interval) - 100000000) <= 100,
          ns(value.it_interval), 100000000);
    ssize_t got = read(fd, &ticks, sizeof(ticks));
    int64_t actual = elapsed(started);
    int64_t expected = INT64_C(200000000) * denominator / numerator;
    if (wallclock_real && (clock == CLOCK_REALTIME || clock == CLOCK_REALTIME_ALARM))
        expected = 200000000;
    snprintf(name, sizeof(name), "timerfd-%d-absolute", clock);
    check(name, got == sizeof(ticks) && ticks >= 1 &&
                llabs(actual - expected) < expected / 3 + 5000000,
          actual, expected);
    started = counter();
    got = read(fd, &ticks, sizeof(ticks));
    actual = elapsed(started);
    expected = INT64_C(100000000) * denominator / numerator;
    if (wallclock_real && (clock == CLOCK_REALTIME || clock == CLOCK_REALTIME_ALARM))
        expected = 100000000;
    snprintf(name, sizeof(name), "timerfd-%d-periodic", clock);
    check(name, got == sizeof(ticks) && ticks >= 1 &&
                llabs(actual - expected) < expected / 3 + 5000000,
          actual, expected);
    timer = (struct itimerspec){0};
    result = timerfd_settime(fd, 0, &timer, &old);
    snprintf(name, sizeof(name), "timerfd-%d-old-interval", clock);
    check(name, !result && llabs(ns(old.it_interval) - 100000000) <= 100,
          ns(old.it_interval), 100000000);

    /* A timer already armed before the rate change must be reprogrammed too. */
    if (rate(1, 1)) { close(fd); return 1; }
    timer.it_value = timestamp(200000000);
    timer.it_interval = timestamp(0);
    result = timerfd_settime(fd, 0, &timer, NULL);
    started = counter();
    if (rate(numerator, denominator)) { close(fd); return 1; }
    got = read(fd, &ticks, sizeof(ticks));
    actual = elapsed(started);
    expected = INT64_C(200000000) * denominator / numerator;
    snprintf(name, sizeof(name), "timerfd-%d-inflight-rate", clock);
    check(name, !result && got == sizeof(ticks) &&
                llabs(actual - expected) < expected / 3 + 5000000,
          actual, expected);
    close(fd);
    return 0;
}

static void input_probe(void)
{
    int ui = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    int fds[3] = {-1, -1, -1};
    const int clocks[] = {CLOCK_REALTIME, CLOCK_MONOTONIC, CLOCK_BOOTTIME};
    struct uinput_setup setup = { .id = { .bustype = BUS_VIRTUAL, .vendor = 1, .product = 1 }};
    char sysname[128] = {0}, directory[256], path[300];
    strcpy(setup.name, "MadeInHeaven transient timestamp probe");
    if (ui < 0 || ioctl(ui, UI_SET_EVBIT, EV_KEY) || ioctl(ui, UI_SET_KEYBIT, KEY_F24) ||
        ioctl(ui, UI_DEV_SETUP, &setup) || ioctl(ui, UI_DEV_CREATE)) {
        perror("uinput setup");
        failures++;
        goto done;
    }
    if (ioctl(ui, UI_GET_SYSNAME(sizeof(sysname)), sysname) < 0) {
        perror("UI_GET_SYSNAME");
        failures++;
        goto destroy;
    }
    snprintf(directory, sizeof(directory), "/sys/devices/virtual/input/%s", sysname);
    printf("input_probe sysname=%s directory=%s\n", sysname, directory);
    DIR *dir = opendir(directory);
    struct dirent *entry;
    path[0] = 0;
    if (dir) {
        while ((entry = readdir(dir)))
            if (!strncmp(entry->d_name, "event", 5)) {
                snprintf(path, sizeof(path), "/dev/input/%s", entry->d_name);
                break;
            }
        closedir(dir);
    }
    if (!path[0]) {
        fprintf(stderr, "input event entry missing: directory=%s errno=%d\n", directory, errno);
        failures++;
        goto destroy;
    }
    uint64_t started = counter();
    while (access(path, F_OK) && elapsed(started) < 500000000) {
        struct timespec pause = {.tv_nsec = 1000000};
        nanosleep(&pause, NULL);
    }
    for (unsigned int i = 0; i < 3; i++) {
        fds[i] = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fds[i] < 0 || ioctl(fds[i], EVIOCSCLOCKID, &clocks[i])) {
            fprintf(stderr, "evdev open/clock failed: path=%s fd=%d clock=%d errno=%d\n",
                    path, fds[i], clocks[i], errno);
            failures++;
            goto destroy;
        }
    }
    struct input_event events[] = {
        {.type = EV_KEY, .code = KEY_F24, .value = 1},
        {.type = EV_SYN, .code = SYN_REPORT},
        {.type = EV_KEY, .code = KEY_F24, .value = 0},
        {.type = EV_SYN, .code = SYN_REPORT},
    };
    ssize_t written = write(ui, events, sizeof(events));
    check("uinput-write", written == sizeof(events), written, sizeof(events));
    for (unsigned int i = 0; i < 3; i++) {
        struct input_event buffer[16];
        ssize_t got = read(fds[i], buffer, sizeof(buffer));
        int64_t event_ns = got >= (ssize_t)sizeof(buffer[0]) ?
            (int64_t)buffer[0].input_event_sec * 1000000000 + buffer[0].input_event_usec * 1000 : 0;
        int64_t gap = clock_ns(clocks[i]) - event_ns;
        char name[64];
        snprintf(name, sizeof(name), "evdev-clock-%d", clocks[i]);
        check(name, got >= (ssize_t)sizeof(buffer[0]) && gap >= 0 && gap < 50000000,
              gap, 0);
    }
destroy:
    for (unsigned int i = 0; i < 3; i++)
        if (fds[i] >= 0) close(fds[i]);
    ioctl(ui, UI_DEV_DESTROY);
done:
    if (ui >= 0) close(ui);
}

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    int numerator = atoi(argv[1]), denominator = atoi(argv[2]);
    if (numerator < 1 || numerator > 100 || denominator < 1 || denominator > 64)
        return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    {
        char status[3072];
        int fd = open("/dev/madeinheaven", O_RDONLY | O_CLOEXEC);
        ssize_t n = fd < 0 ? -1 : read(fd, status, sizeof(status) - 1);
        if (fd >= 0) close(fd);
        if (n > 0) {
            status[n] = 0;
            wallclock_real = strstr(status, "wallclock_real=1\n") != NULL;
        }
        printf("wallclock_real=%d\n", wallclock_real);
    }
#if defined(__aarch64__)
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
#else
    uint32_t value;
    __asm__ volatile("mrc p15, 0, %0, c14, c0, 0" : "=r"(value));
    frequency = value;
#endif
    struct sigaction action = { .sa_handler = stop };
    sigemptyset(&action.sa_mask);
    sigaction(SIGALRM, &action, NULL);
    control = open("/dev/madeinheaven", O_WRONLY | O_CLOEXEC);
    if (control < 0 || !frequency) return 2;
    atexit(finish);
    struct itimerval watchdog = { .it_value.tv_sec = 10 + 3 * denominator / numerator };
    if (setitimer(ITIMER_REAL, &watchdog, NULL)) return 2;
    const int clocks[] = {CLOCK_MONOTONIC_COARSE, CLOCK_REALTIME_COARSE};
    int64_t last[] = {clock_ns(clocks[0]), clock_ns(clocks[1])};
    for (unsigned int change = 0; change < 8 && !expired; change++) {
        if (rate(change & 1 ? 1 : numerator, change & 1 ? 1 : denominator)) return 2;
        for (unsigned int j = 0; j < 1000; j++)
            for (unsigned int i = 0; i < 2; i++) {
                int64_t current = clock_ns(clocks[i]);
                if (current < last[i]) {
                    check("coarse-transition", 0, current - last[i], 0);
                }
                last[i] = current;
            }
    }
    printf("test=coarse-transition completed=8 failures=%d\n", failures);
    if (rate(numerator, denominator)) return 2;
    const int timer_clocks[] = {CLOCK_MONOTONIC, CLOCK_REALTIME, CLOCK_BOOTTIME,
                                CLOCK_REALTIME_ALARM, CLOCK_BOOTTIME_ALARM};
    for (unsigned int i = 0; i < 5 && !expired; i++)
        failures += timer_probe(timer_clocks[i], numerator, denominator);
    if (!expired) input_probe();
    rate(1, 1);
    watchdog = (struct itimerval){0};
    setitimer(ITIMER_REAL, &watchdog, NULL);
    failures += expired != 0;
    printf("device_probe=%s failures=%d signal=%d end_policy=rate1_preserve_offset\n",
           failures ? "FAIL" : "PASS", failures, expired);
    return failures ? 1 : 0;
}
