#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/futex.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int control_fd = -1;
static uint64_t frequency;
static volatile sig_atomic_t watchdog_fired;
static int failures;
static int wallclock_real;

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
    int result = raw ? syscall(SYS_clock_gettime, clock, &value)
                     : clock_gettime(clock, &value);
    if (result) {
        perror("clock_gettime");
        exit(2);
    }
    return (int64_t)value.tv_sec * INT64_C(1000000000) + value.tv_nsec;
}

static int command(const char *text)
{
    size_t length = strlen(text);
    ssize_t result;
    do {
        result = write(control_fd, text, length);
    } while (result < 0 && errno == EINTR);
    if (result != (ssize_t)length) {
        perror("madeinheaven command");
        return -1;
    }
    return 0;
}

static void watchdog(int signal_number)
{
    int saved = errno;
    ssize_t result;
    (void)signal_number;
    watchdog_fired = 1;
    if (control_fd >= 0) {
        result = write(control_fd, "reset\n", 6);
        (void)result;
    }
    errno = saved;
}

static void alarm_after(int microseconds)
{
    struct itimerval timer = {0};
    timer.it_value.tv_sec = microseconds / 1000000;
    timer.it_value.tv_usec = microseconds % 1000000;
    if (setitimer(ITIMER_REAL, &timer, NULL)) {
        perror("setitimer");
        exit(2);
    }
}

static int status_ready(void)
{
    char buffer[2048];
    int fd = open("/dev/madeinheaven", O_RDONLY | O_CLOEXEC);
    ssize_t length;
    if (fd < 0)
        return 0;
    length = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (length <= 0)
        return 0;
    buffer[length] = 0;
    return strstr(buffer, "unload_ready=1\n") != NULL;
}

static int64_t status_wait_rejected(void)
{
    char buffer[2048];
    int fd = open("/dev/madeinheaven", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t length = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (length <= 0)
        return -1;
    buffer[length] = 0;
    char *field = strstr(buffer, "\nwait_rejected=");
    return field ? strtoll(field + strlen("\nwait_rejected="), NULL, 10) : -1;
}

static void finish(void)
{
    if (control_fd >= 0) {
        command("reset\n");
        alarm_after(0);
        close(control_fd);
        control_fd = -1;
    }
}

static void check_clocks(const char *phase, int tolerance_ms)
{
    const clockid_t clocks[] = {CLOCK_REALTIME, CLOCK_MONOTONIC, CLOCK_BOOTTIME,
        CLOCK_MONOTONIC_RAW, CLOCK_REALTIME_COARSE, CLOCK_MONOTONIC_COARSE, CLOCK_TAI};
    for (unsigned int i = 0; i < sizeof(clocks) / sizeof(clocks[0]); i++) {
        int64_t a = clock_ns(clocks[i], 0);
        int64_t b = clock_ns(clocks[i], 1);
        int64_t gap = a - b;
        int pass = llabs(gap) <= (int64_t)tolerance_ms * 1000000;
        printf("phase=%s clock=%d libc_ns=%" PRId64 " syscall_ns=%" PRId64
               " gap_ns=%" PRId64 " check=%s\n", phase, clocks[i], a, b, gap,
               pass ? "PASS" : "FAIL");
        if (!pass)
            failures++;
    }
}

static void check_timeval(const char *phase)
{
    struct timeval libc_value, syscall_value;
    int a = gettimeofday(&libc_value, NULL);
    int b = syscall(SYS_gettimeofday, &syscall_value, NULL);
    int64_t libc_ns = (int64_t)libc_value.tv_sec * 1000000000 + libc_value.tv_usec * 1000;
    int64_t syscall_ns = (int64_t)syscall_value.tv_sec * 1000000000 + syscall_value.tv_usec * 1000;
    int64_t realtime = clock_ns(CLOCK_REALTIME, 1);
    int pass = !a && !b && llabs(libc_ns - realtime) < 20000000 &&
               llabs(syscall_ns - realtime) < 20000000;
    printf("phase=%s gettimeofday_libc_ns=%" PRId64 " gettimeofday_syscall_ns=%" PRId64
           " realtime_ns=%" PRId64 " check=%s\n", phase, libc_ns, syscall_ns, realtime,
           pass ? "PASS" : "FAIL");
    if (!pass)
        failures++;
}

static void wait_check(const char *name, int64_t elapsed, int num, int den,
                       int result, int expected_result, int actual_errno, int expected_errno)
{
    int64_t expected = INT64_C(100000000) * den / num;
    int64_t tolerance = expected / 3 + 3000000;
    int pass = llabs(elapsed - expected) <= tolerance && result == expected_result &&
               (!expected_errno || actual_errno == expected_errno) && !watchdog_fired;
    printf("wait=%s physical_ns=%" PRId64 " expected_ns=%" PRId64
           " result=%d errno=%d check=%s\n", name, elapsed, expected, result,
           actual_errno, pass ? "PASS" : "FAIL");
    if (!pass)
        failures++;
}

static void check_waits(int num, int den)
{
    struct timespec request = {.tv_sec = 0, .tv_nsec = 100000000};
    struct epoll_event event;
    int word = 0;
    int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    uint64_t start;
    int result, saved_errno;
    int64_t deadline;

    if (epoll_fd < 0) {
        perror("epoll_create1");
        failures++;
        return;
    }
    start = ticks();
    errno = 0;
    result = syscall(SYS_nanosleep, &request, NULL);
    saved_errno = errno;
    wait_check("nanosleep-relative", physical_ns(start), num, den, result, 0,
               saved_errno, 0);

    if (watchdog_fired)
        goto done;
    deadline = clock_ns(CLOCK_MONOTONIC, 0) + 100000000;
    request.tv_sec = deadline / 1000000000;
    request.tv_nsec = deadline % 1000000000;
    start = ticks();
    errno = 0;
    result = syscall(SYS_clock_nanosleep, CLOCK_MONOTONIC, TIMER_ABSTIME, &request, NULL);
    saved_errno = errno;
    wait_check("nanosleep-monotonic-absolute", physical_ns(start), num, den, result, 0,
               saved_errno, 0);

    if (watchdog_fired)
        goto done;
    request.tv_sec = 0;
    request.tv_nsec = 100000000;
    start = ticks();
    errno = 0;
    result = syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 0, &request, NULL, 0);
    saved_errno = errno;
    wait_check("futex-relative", physical_ns(start), num, den, result, -1,
               saved_errno, ETIMEDOUT);

    if (watchdog_fired)
        goto done;
    deadline = clock_ns(CLOCK_MONOTONIC, 0) + 100000000;
    request.tv_sec = deadline / 1000000000;
    request.tv_nsec = deadline % 1000000000;
    start = ticks();
    errno = 0;
    result = syscall(SYS_futex, &word, FUTEX_WAIT_BITSET_PRIVATE, 0, &request, NULL,
                     FUTEX_BITSET_MATCH_ANY);
    saved_errno = errno;
    wait_check("futex-monotonic-absolute", physical_ns(start), num, den, result, -1,
               saved_errno, ETIMEDOUT);

    if (watchdog_fired)
        goto done;
    deadline = clock_ns(CLOCK_REALTIME, 0) + 100000000;
    request.tv_sec = deadline / 1000000000;
    request.tv_nsec = deadline % 1000000000;
    start = ticks();
    errno = 0;
    result = syscall(SYS_futex, &word, FUTEX_WAIT_BITSET_PRIVATE | FUTEX_CLOCK_REALTIME,
                     0, &request, NULL, FUTEX_BITSET_MATCH_ANY);
    saved_errno = errno;
    wait_check("futex-realtime-absolute", physical_ns(start),
               wallclock_real ? 1 : num, wallclock_real ? 1 : den, result, -1,
               saved_errno, ETIMEDOUT);

    if (watchdog_fired)
        goto done;
    start = ticks();
    errno = 0;
    result = epoll_wait(epoll_fd, &event, 1, 100);
    saved_errno = errno;
    wait_check("epoll-relative", physical_ns(start), num, den, result, 0, saved_errno, 0);

    if (watchdog_fired)
        goto done;
    start = ticks();
    errno = 0;
    result = poll(NULL, 0, 100);
    saved_errno = errno;
    wait_check("poll-relative", physical_ns(start), num, den, result, 0, saved_errno, 0);

    if (watchdog_fired)
        goto done;
    request.tv_sec = 0;
    request.tv_nsec = 100000000;
    start = ticks();
    errno = 0;
    result = ppoll(NULL, 0, &request, NULL);
    saved_errno = errno;
    wait_check("ppoll-relative", physical_ns(start), num, den, result, 0, saved_errno, 0);

    if (watchdog_fired)
        goto done;
    {
        struct timeval timeout = {.tv_sec = 0, .tv_usec = 100000};
        start = ticks();
        errno = 0;
        result = select(0, NULL, NULL, NULL, &timeout);
        saved_errno = errno;
        wait_check("select-relative", physical_ns(start), num, den, result, 0, saved_errno, 0);
    }

    if (watchdog_fired)
        goto done;
    request.tv_sec = 0;
    request.tv_nsec = 100000000;
    start = ticks();
    errno = 0;
    result = pselect(0, NULL, NULL, NULL, &request, NULL);
    saved_errno = errno;
    wait_check("pselect-relative", physical_ns(start), num, den, result, 0, saved_errno, 0);

    if (!watchdog_fired) {
        int pipe_fds[2];
        if (pipe(pipe_fds)) {
            perror("pipe");
            failures++;
        } else {
            char value = 0;
            fd_set readable;
            struct timeval timeout = {.tv_sec = 0, .tv_usec = 100000};
            ssize_t written = write(pipe_fds[1], &value, 1);
            FD_ZERO(&readable);
            FD_SET(pipe_fds[0], &readable);
            result = select(pipe_fds[0] + 1, &readable, NULL, NULL, &timeout);
            int64_t remaining = (int64_t)timeout.tv_sec * 1000000000 + timeout.tv_usec * 1000;
            int pass = written == 1 && result == 1 && remaining >= 80000000 &&
                       remaining <= 100000000;
            printf("remaining=select-ready virtual_ns=%" PRId64 " check=%s\n",
                   remaining, pass ? "PASS" : "FAIL");
            if (!pass)
                failures++;
            if (written == 1) {
                struct pollfd ready = {.fd = pipe_fds[0], .events = POLLIN};
                struct timespec huge = {
                    .tv_sec = (time_t)(sizeof(time_t) == 8 ? INT64_MAX / 2 : INT32_MAX),
                    .tv_nsec = 0,
                };
                int64_t rejected_before = status_wait_rejected();
                result = ppoll(&ready, 1, &huge, NULL);
                pass = result == 1 && (ready.revents & POLLIN);
                printf("boundary=ppoll-ready result=%d check=%s\n",
                       result, pass ? "PASS" : "FAIL");
                if (!pass)
                    failures++;
                word = 1;
                errno = 0;
                result = syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 0, &huge, NULL, 0);
                saved_errno = errno;
                pass = result == -1 && saved_errno == EAGAIN;
                printf("boundary=futex-mismatch result=%d errno=%d check=%s\n",
                       result, saved_errno, pass ? "PASS" : "FAIL");
                if (!pass)
                    failures++;
                int64_t rejected_after = status_wait_rejected();
                pass = rejected_before < 0 || rejected_after == rejected_before;
                printf("boundary=wait-rejected before=%" PRId64 " after=%" PRId64
                       " check=%s\n", rejected_before, rejected_after,
                       pass ? "PASS" : "FAIL");
                if (!pass)
                    failures++;
            }
            close(pipe_fds[0]);
            close(pipe_fds[1]);
        }
    }
done:
    close(epoll_fd);
}

int main(int argc, char **argv)
{
    int num = argc == 3 ? atoi(argv[1]) : 1;
    int den = argc == 3 ? atoi(argv[2]) : 1;
    struct sigaction action = {.sa_handler = watchdog};
    char text[64];
    uint64_t started, recovery_start;
    int64_t before, after, previous;
    int64_t max_regression = 0;
    int64_t last_by_path[2] = {0, 0};
    int path_regressions[2] = {0, 0};
    int regressions = 0;

    if ((argc != 1 && argc != 3) || num < 1 || num > 100 || den < 1 || den > 64 ||
        num > den * 100)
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
#elif defined(__arm__)
    {
        uint32_t counter_frequency;
        __asm__ volatile("mrc p15, 0, %0, c14, c0, 0" : "=r"(counter_frequency));
        frequency = counter_frequency;
    }
#endif
    sigemptyset(&action.sa_mask);
    sigaction(SIGALRM, &action, NULL);
    atexit(finish);
    check_clocks("baseline", 20);
    check_timeval("baseline");
    if (argc == 3) {
        control_fd = open("/dev/madeinheaven", O_WRONLY | O_CLOEXEC);
        if (control_fd < 0) {
            perror("open madeinheaven");
            return 2;
        }
        if (!status_ready()) {
            fprintf(stderr, "module_not_at_baseline\n");
            return 2;
        }
        snprintf(text, sizeof(text), "rate %d %d\n", num, den);
        if (command(text))
            return 2;
        alarm_after(num > 10 * den ? 20000 : 2500000 * den / num);
        /* Wait for the next vDSO publication, bounded by the hardware counter. */
        started = ticks();
        while (physical_ns(started) < 10000000 && !watchdog_fired) {
            if (physical_ns(started) >= 1000000 &&
                llabs(clock_ns(CLOCK_MONOTONIC, 0) -
                      clock_ns(CLOCK_MONOTONIC, 1)) < 1000000)
                break;
            syscall(SYS_sched_yield);
        }
    }
    check_clocks("active", num > 10 * den ? 5 : 20);
    started = ticks();
    before = clock_ns(CLOCK_MONOTONIC, 0);
    check_waits(num, den);
    after = clock_ns(CLOCK_MONOTONIC, 0);
    printf("rate=%d/%d physical_ns=%" PRId64 " virtual_ns=%" PRId64
           " watchdog_fired=%d\n", num, den, physical_ns(started), after - before,
           watchdog_fired);
    check_timeval("active-end");
    if (watchdog_fired)
        failures++;
    if (argc == 3) {
        previous = clock_ns(CLOCK_MONOTONIC, 0);
        command("reset\n");
        alarm_after(0);
        recovery_start = ticks();
        while (!status_ready() && physical_ns(recovery_start) < INT64_C(60000000000)) {
            struct timespec pause = {.tv_sec = 0, .tv_nsec = 1000000};
            for (int i = 0; i < 2048; i++) {
                after = clock_ns(CLOCK_MONOTONIC, i & 1);
                if (after < previous) {
                    if (regressions < 6)
                        printf("regression path=%s before_ns=%" PRId64
                               " after_ns=%" PRId64 " back_ns=%" PRId64 "\n",
                               i & 1 ? "syscall" : "libc", previous, after,
                               previous - after);
                    if (previous - after > max_regression)
                        max_regression = previous - after;
                    regressions++;
                }
                if (after < last_by_path[i & 1])
                    path_regressions[i & 1]++;
                last_by_path[i & 1] = after;
                previous = after;
            }
            syscall(SYS_nanosleep, &pause, NULL);
        }
        printf("recovery_physical_ns=%" PRId64 " regressions=%d max_back_ns=%" PRId64
               " libc_back=%d syscall_back=%d unload_ready=%d\n",
               physical_ns(recovery_start), regressions, max_regression,
               path_regressions[0], path_regressions[1], status_ready());
        if (regressions || !status_ready())
            failures++;
        check_clocks("restored", 20);
        check_timeval("restored");
        finish();
    }
    printf("compat_probe=%s failures=%d\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
