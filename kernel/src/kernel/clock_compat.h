/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MADEINHEAVEN_CLOCK_COMPAT_H
#define MADEINHEAVEN_CLOCK_COMPAT_H

#include <linux/futex.h>
#include <linux/hrtimer.h>
#include <linux/hashtable.h>
#include <linux/sched.h>
#include <asm/processor.h>
#include <asm/unistd.h>
#include <vdso/time32.h>
#include "ipc_compat.h"

static atomic64_t cm_compat_reads = ATOMIC64_INIT(0);
static atomic64_t cm_compat_waits = ATOMIC64_INIT(0);
static atomic64_t cm_posix_rejected = ATOMIC64_INIT(0);
static atomic64_t cm_wait_rejected = ATOMIC64_INIT(0);
static atomic64_t cm_wait_saturated = ATOMIC64_INIT(0);

struct cm_posix_call {
    struct timespec64 *value;
    clockid_t clock;
};

static int cm_posix_enter(struct kretprobe_instance *instance, struct pt_regs *regs)
{
    struct cm_posix_call *call = (struct cm_posix_call *)instance->data;

    call->clock = regs->regs[0];
    call->value = (struct timespec64 *)regs->regs[1];
    return 0;
}
NOKPROBE_SYMBOL(cm_posix_enter);

static int cm_posix_return(struct kretprobe_instance *instance, struct pt_regs *regs)
{
    struct cm_posix_call *call = (struct cm_posix_call *)instance->data;
    struct cm_shadow_state state;
    struct system_time_snapshot snapshot;
    s64 now;
    s64 value, offset;
    bool calendar = cm_wallclock(call->clock);

    if ((int)regs->regs[0] || !call->value)
        return 0;
    state = cm_current_shadow_state();
    if (!calendar && !state.active)
        return 0;
    if (!timespec64_valid_strict(call->value))
        goto rejected;
    value = timespec64_to_ns(call->value);
    /* Map the returned timestamp's instant, not the later return-handler time. */
    switch (call->clock) {
    case CLOCK_MONOTONIC:
    case CLOCK_MONOTONIC_COARSE:
        now = value;
        break;
    case CLOCK_REALTIME:
    case CLOCK_REALTIME_COARSE:
        now = value - READ_ONCE(cm_clock_real_offset);
        break;
    case CLOCK_BOOTTIME:
        now = value - READ_ONCE(cm_clock_boot_offset);
        break;
    case CLOCK_TAI:
        now = value - READ_ONCE(cm_clock_tai_offset);
        break;
    case CLOCK_MONOTONIC_RAW:
        ktime_get_snapshot(&snapshot);
        now = value + (snapshot.real - READ_ONCE(cm_clock_real_offset)) - snapshot.raw;
        break;
    default:
        return 0;
    }
    if (!(calendar ? cm_wallclock_offset_at(state, now, &offset) :
                     cm_shadow_offset_at(state, now, &offset)) ||
        check_add_overflow(value, offset, &value))
        goto rejected;
    *call->value = ns_to_timespec64(value);
    atomic64_inc(&cm_compat_reads);
    return 0;
rejected:
    atomic64_inc(&cm_posix_rejected);
    atomic64_inc(&cm_shadow_rejected);
    return 0;
}
NOKPROBE_SYMBOL(cm_posix_return);

#define CM_POSIX_PROBE(name) { \
    .kp = { .symbol_name = name }, \
    .entry_handler = cm_posix_enter, .handler = cm_posix_return, \
    .maxactive = 64, .data_size = sizeof(struct cm_posix_call), \
}

static struct kretprobe cm_posix_probes[] = {
    CM_POSIX_PROBE("posix_get_realtime_timespec"),
    CM_POSIX_PROBE("posix_get_monotonic_timespec"),
    CM_POSIX_PROBE("posix_get_boottime_timespec"),
    CM_POSIX_PROBE("posix_get_monotonic_raw"),
    CM_POSIX_PROBE("posix_get_realtime_coarse"),
    CM_POSIX_PROBE("posix_get_monotonic_coarse"),
    CM_POSIX_PROBE("posix_get_tai_timespec"),
};

struct cm_timeval_call {
    void __user *value;
    bool compat;
};

static int cm_timeval_enter(struct kretprobe_instance *instance, struct pt_regs *regs)
{
    struct cm_timeval_call *call = (struct cm_timeval_call *)instance->data;
    struct pt_regs *user = (struct pt_regs *)regs->regs[0];

    call->value = (void __user *)user->regs[0];
    call->compat = compat_user_mode(user);
    return !call->value;
}
NOKPROBE_SYMBOL(cm_timeval_enter);

static int cm_timeval_return(struct kretprobe_instance *instance, struct pt_regs *regs)
{
    struct cm_timeval_call *call = (struct cm_timeval_call *)instance->data;
    struct cm_shadow_state state = cm_current_shadow_state();
    struct __kernel_old_timeval native;
    struct old_timeval32 compat;
    struct timespec64 mapped;
    unsigned long missing;
    s64 value, usec, offset, seconds;
    size_t size = call->compat ? sizeof(compat) : sizeof(native);

    if ((long)regs->regs[0] ||
        !access_ok(call->value, size))
        return 0;
    /* The original syscall has just written this buffer. Never fault or sleep
     * from a probe if another thread concurrently changes its mapping. */
    pagefault_disable();
    if (call->compat) {
        missing = __copy_from_user_inatomic(&compat, call->value, sizeof(compat));
        seconds = compat.tv_sec;
        usec = compat.tv_usec;
    } else {
        missing = __copy_from_user_inatomic(&native, call->value, sizeof(native));
        seconds = native.tv_sec;
        usec = native.tv_usec;
    }
    if (missing || seconds < 0 || seconds >= KTIME_SEC_MAX || usec < 0 || usec >= USEC_PER_SEC)
        goto rejected;
    value = seconds * NSEC_PER_SEC + usec * NSEC_PER_USEC;
    if (!cm_wallclock_offset_at(state, value - READ_ONCE(cm_clock_real_offset), &offset) ||
        check_add_overflow(value, offset, &value))
        goto rejected;
    mapped = ns_to_timespec64(value);
    seconds = mapped.tv_sec;
    usec = mapped.tv_nsec / NSEC_PER_USEC;
    if (call->compat) {
        if (seconds < S32_MIN || seconds > S32_MAX)
            goto rejected;
        compat.tv_sec = seconds;
        compat.tv_usec = usec;
        missing = __copy_to_user_inatomic(call->value, &compat, sizeof(compat));
    } else {
        native.tv_sec = seconds;
        native.tv_usec = usec;
        missing = __copy_to_user_inatomic(call->value, &native, sizeof(native));
    }
    if (missing)
        goto rejected;
    pagefault_enable();
    atomic64_inc(&cm_compat_reads);
    return 0;
rejected:
    pagefault_enable();
    atomic64_inc(&cm_posix_rejected);
    atomic64_inc(&cm_shadow_rejected);
    return 0;
}
NOKPROBE_SYMBOL(cm_timeval_return);

#define CM_TIMEVAL_PROBE(name) { \
    .kp = { .symbol_name = name }, \
    .entry_handler = cm_timeval_enter, .handler = cm_timeval_return, \
    .maxactive = 128, .data_size = sizeof(struct cm_timeval_call), \
}
static struct kretprobe cm_timeval_probes[] = {
    CM_TIMEVAL_PROBE("__arm64_sys_gettimeofday"),
    CM_TIMEVAL_PROBE("__arm64_compat_sys_gettimeofday"),
};
static unsigned int cm_timeval_count;

static bool cm_inverse_delta(const struct cm_shadow_state *state, s64 value,
                             s64 *result)
{
    if (!state->numerator) {
        *result = value > 0 ? KTIME_MAX : 0;
        return true;
    }
    if (!cm_signed_scale(value, state->denominator, cm_magnitude(state->numerator),
                          state->numerator < 0, result)) {
        *result = ((value < 0) != (state->numerator < 0)) ? -KTIME_MAX : KTIME_MAX;
        atomic64_inc(&cm_wait_saturated);
    }
    return true;
}

static bool cm_inverse_duration(const struct cm_shadow_state *state, s64 value,
                                s64 *result)
{
    if (value <= 0) {
        *result = 0;
        return true;
    }
    cm_inverse_delta(state, value, result);
    if (*result < 0)
        *result = 0;
    return true;
}

static bool cm_inverse_deadline(const struct cm_shadow_state *state, s64 deadline,
                                s64 real_now, s64 mono_now, bool virtual_absolute,
                                s64 *result)
{
    s64 offset = 0, now, remaining;

    if (virtual_absolute && !cm_shadow_offset(state, mono_now, &offset))
        return false;
    if (check_add_overflow(real_now, offset, &now) ||
        check_sub_overflow(deadline, now, &remaining) ||
        !cm_inverse_delta(state, remaining, &remaining))
        return false;
    if (remaining < 0)
        remaining = 0;
    if (check_add_overflow(real_now, remaining, result)) {
        *result = KTIME_MAX;
        atomic64_inc(&cm_wait_saturated);
    }
    return true;
}

struct cm_futex_call {
    struct hlist_node node;
    struct task_struct *task;
    struct hrtimer_sleeper *sleeper;
    s64 deadline;
    u64 generation;
    bool realtime;
};

struct cm_futex_queue_call {
    struct cm_futex_call *wait;
};

static DEFINE_HASHTABLE(cm_futex_calls, 10);
static DEFINE_SPINLOCK(cm_futex_lock);
static atomic64_t cm_futex_retimed = ATOMIC64_INIT(0);
static atomic64_t cm_futex_early = ATOMIC64_INIT(0);

static bool cm_futex_deadline(struct cm_futex_call *call,
                              const struct cm_shadow_state *state, s64 *deadline)
{
    struct cm_shadow_state mapping = call->realtime ? cm_wallclock_state(*state) : *state;
    s64 mono = ktime_get();
    s64 now = call->realtime ? ktime_get_real() : mono;

    return cm_inverse_deadline(&mapping, call->deadline, now, mono, true, deadline);
}

static void cm_futex_retime(void)
{
    struct cm_futex_call *call;
    struct cm_shadow_state state;
    unsigned int bucket;
    unsigned long flags;
    s64 deadline;

    spin_lock_irqsave(&cm_futex_lock, flags);
    state = cm_shadow_snapshot();
    hash_for_each(cm_futex_calls, bucket, call, node) {
        struct hrtimer *timer;
        u64 generation = call->realtime ? state.wallclock_generation : state.generation;

        if (!call->sleeper || call->generation == generation ||
            !cm_futex_deadline(call, &state, &deadline))
            continue;
        timer = &call->sleeper->timer;
        /* A zero result includes the interval before the native code arms the
         * stack timer. Leave that interval alone; the return hook retries an
         * early expiry through futex_wait's existing spurious-wakeup path. */
        if (hrtimer_try_to_cancel(timer) != 1)
            continue;
        hrtimer_set_expires(timer, deadline);
        hrtimer_start_expires(timer, HRTIMER_MODE_ABS);
        call->generation = generation;
        atomic64_inc(&cm_futex_retimed);
    }
    spin_unlock_irqrestore(&cm_futex_lock, flags);
}

static int cm_futex_user_operation(void)
{
    struct pt_regs *user = task_pt_regs(current);

    if (!user)
        return -1;
    if (compat_user_mode(user)) {
        if (!user->syscallno)
            return -1;
    } else if (user->syscallno == __NR_restart_syscall) {
        return -1;
    }
    return (int)user->regs[1];
}
NOKPROBE_SYMBOL(cm_futex_user_operation);

static int cm_futex_map_call(struct kretprobe_instance *instance,
                             int operation, ktime_t *timeout)
{
    struct cm_futex_call *call = (void *)instance->data;
    int command = operation & FUTEX_CMD_MASK;
    s64 mono_now = ktime_get();
    s64 now = mono_now, deadline, offset;
    unsigned long flags;
    struct cm_shadow_state state = cm_current_shadow_state();

    if (!timeout || cm_ui_physical_current() ||
        cm_display_physical_pid(task_tgid(current)) ||
        cm_audio_physical_pid(task_tgid(current)) ||
        (command != FUTEX_WAIT && command != FUTEX_WAIT_BITSET))
        return 1;
    call->realtime = (operation & FUTEX_CLOCK_REALTIME) || command == FUTEX_LOCK_PI;
    if (call->realtime) {
        now = ktime_get_real();
        state = cm_wallclock_state(state);
    }
    if (!cm_inverse_deadline(&state, *timeout, now, mono_now,
                             command != FUTEX_WAIT, &deadline)) {
        atomic64_inc(&cm_wait_rejected);
        atomic64_inc(&cm_shadow_rejected);
        return 1;
    }
    /* FUTEX_WAIT has already had physical now added by the native syscall.
     * Add only the mapping offset to retain its virtual absolute deadline. */
    call->deadline = *timeout;
    if (command == FUTEX_WAIT) {
        if (!cm_shadow_offset(&state, mono_now, &offset) ||
            check_add_overflow(call->deadline, offset, &call->deadline))
            return 1;
    }
    *timeout = deadline;
    call->task = current;
    call->sleeper = NULL;
    call->generation = state.generation;
    spin_lock_irqsave(&cm_futex_lock, flags);
    hash_add(cm_futex_calls, &call->node, (unsigned long)current);
    spin_unlock_irqrestore(&cm_futex_lock, flags);
    atomic64_inc(&cm_compat_waits);
    return 0;
}
NOKPROBE_SYMBOL(cm_futex_map_call);

/* 6.12 inlines do_futex() into __arm64_sys_futex(); probe futex_wait() instead.
 * futex_wait(uaddr, flags, val, ktime_t *abs_time, bitset): the mapped timeout
 * pointer is argument 4 (regs[3]). The original user op word is read from the
 * task's syscall registers to tell FUTEX_WAIT (relative) from FUTEX_WAIT_BITSET. */
static int cm_futex_wait_enter(struct kretprobe_instance *instance,
                               struct pt_regs *regs)
{
    int operation = cm_futex_user_operation();
    ktime_t *timeout = (ktime_t *)regs->regs[3];

    if (operation < 0 || (operation & FUTEX_CMD_MASK) == FUTEX_WAIT_REQUEUE_PI ||
        (operation & FUTEX_CMD_MASK) == FUTEX_LOCK_PI)
        return 1;
    return cm_futex_map_call(instance, operation, timeout);
}
NOKPROBE_SYMBOL(cm_futex_wait_enter);

/* Kept for the 32-bit time32 futex path that still calls do_futex directly. */
static int cm_futex_enter(struct kretprobe_instance *instance, struct pt_regs *regs)
{
    return cm_futex_map_call(instance, (int)regs->regs[1],
                             (ktime_t *)regs->regs[3]);
}
NOKPROBE_SYMBOL(cm_futex_enter);

static int cm_futex_return(struct kretprobe_instance *instance, struct pt_regs *regs)
{
    struct cm_futex_call *call = (void *)instance->data;
    unsigned long flags;

    spin_lock_irqsave(&cm_futex_lock, flags);
    hash_del(&call->node);
    spin_unlock_irqrestore(&cm_futex_lock, flags);
    return 0;
}
NOKPROBE_SYMBOL(cm_futex_return);

static int cm_futex_queue_enter(struct kretprobe_instance *instance, struct pt_regs *regs)
{
    struct cm_futex_queue_call *queue = (void *)instance->data;
    struct cm_futex_call *call;
    struct hrtimer_sleeper *sleeper = (void *)regs->regs[2];
    struct cm_shadow_state state;
    unsigned long flags;
    s64 deadline;

    if (!sleeper)
        return 1;
    spin_lock_irqsave(&cm_futex_lock, flags);
    hash_for_each_possible(cm_futex_calls, call, node, (unsigned long)current) {
        if (call->task != current)
            continue;
        state = cm_shadow_snapshot();
        if (!cm_futex_deadline(call, &state, &deadline))
            break;
        /* Native futex_wait_queue arms this timer after queueing the task. */
        hrtimer_set_expires(&sleeper->timer, deadline);
        call->sleeper = sleeper;
        call->generation = call->realtime ? state.wallclock_generation : state.generation;
        queue->wait = call;
        spin_unlock_irqrestore(&cm_futex_lock, flags);
        return 0;
    }
    spin_unlock_irqrestore(&cm_futex_lock, flags);
    return 1;
}
NOKPROBE_SYMBOL(cm_futex_queue_enter);

static int cm_futex_queue_return(struct kretprobe_instance *instance, struct pt_regs *regs)
{
    struct cm_futex_queue_call *queue = (void *)instance->data;
    struct cm_futex_call *call = queue->wait;
    struct cm_shadow_state state;
    s64 mono, now, offset, virtual_now;
    unsigned long flags;

    spin_lock_irqsave(&cm_futex_lock, flags);
    state = cm_shadow_snapshot();
    if (call->realtime)
        state = cm_wallclock_state(state);
    mono = ktime_get();
    now = call->realtime ? ktime_get_real() : mono;
    if (!READ_ONCE(call->sleeper->task) &&
        cm_shadow_offset(&state, mono, &offset) &&
        !check_add_overflow(now, offset, &virtual_now) &&
        call->deadline > virtual_now) {
        /* Preserve the native futex wait/requeue and signal handling. A timer
         * that expired under an old rate must not report ETIMEDOUT early. */
        WRITE_ONCE(call->sleeper->task, current);
        atomic64_inc(&cm_futex_early);
    }
    call->sleeper = NULL;
    spin_unlock_irqrestore(&cm_futex_lock, flags);
    return 0;
}
NOKPROBE_SYMBOL(cm_futex_queue_return);

static struct kretprobe cm_futex_probes[] = {
    { .kp = { .symbol_name = "futex_wait" }, .entry_handler = cm_futex_wait_enter,
      .handler = cm_futex_return, .maxactive = 4096,
      .data_size = sizeof(struct cm_futex_call) },
    { .kp = { .symbol_name = "futex_wait_queue" },
      .entry_handler = cm_futex_queue_enter, .handler = cm_futex_queue_return,
      .maxactive = 4096, .data_size = sizeof(struct cm_futex_queue_call) },
};
static unsigned int cm_futex_probe_count;

static int cm_nanosleep_enter(struct kprobe *probe, struct pt_regs *regs)
{
    struct hrtimer_sleeper *sleeper = (struct hrtimer_sleeper *)regs->regs[0];
    struct hrtimer *timer = &sleeper->timer;
    s64 mono_now = ktime_get();
    s64 now = mono_now, timeout, slack;
    clockid_t clock;
    struct cm_shadow_state state = cm_current_shadow_state();

    /* A restart block already contains the physical deadline from the first call. */
    if (task_pt_regs(current)->syscallno ==
            (compat_user_mode(task_pt_regs(current)) ? 0 : __NR_restart_syscall))
        return 0;
    clock = timer->base->clockid;
    if (!(regs->regs[1] & HRTIMER_MODE_REL) && cm_wallclock(clock))
        state = cm_wallclock_state(state);
    if (!state.active)
        return 0;
    slack = hrtimer_get_expires(timer) - hrtimer_get_softexpires(timer);
    if (!cm_inverse_duration(&state, slack, &slack))
        goto rejected;
    if (regs->regs[1] & HRTIMER_MODE_REL) {
        if (!cm_inverse_duration(&state, hrtimer_get_softexpires(timer), &timeout))
            goto rejected;
    } else {
        if (clock == CLOCK_REALTIME)
            now = ktime_get_real();
        else if (clock == CLOCK_BOOTTIME)
            now = ktime_get_boottime();
        else if (clock == CLOCK_TAI)
            now = ktime_get_clocktai();
        else if (clock != CLOCK_MONOTONIC)
            return 0;
        if (!cm_inverse_deadline(&state, hrtimer_get_softexpires(timer), now,
                                 mono_now, true, &timeout))
            goto rejected;
    }
    hrtimer_set_expires_range_ns(timer, timeout, slack);
    atomic64_inc(&cm_compat_waits);
    return 0;
rejected:
    atomic64_inc(&cm_wait_rejected);
    atomic64_inc(&cm_shadow_rejected);
    return 0;
}
NOKPROBE_SYMBOL(cm_nanosleep_enter);

/* 6.12 do_epoll_wait(int epfd, events, maxevents, struct timespec64 *to):
 * ep_timeout_to_timespec() has already turned the ms timeout into an absolute
 * kernel-local deadline, exactly like the poll/select end_time paths. */
static int cm_epoll_enter(struct kprobe *probe, struct pt_regs *regs)
{
    struct timespec64 *end = (struct timespec64 *)regs->regs[3];
    s64 now = ktime_get(), deadline;
    struct cm_shadow_state state = cm_current_shadow_state();

    if (!state.active || !end || (!end->tv_sec && !end->tv_nsec))
        return 0;
    if (!timespec64_valid(end) ||
        !cm_inverse_deadline(&state, timespec64_to_ns(end), now, now, false,
                             &deadline)) {
        atomic64_inc(&cm_wait_rejected);
        atomic64_inc(&cm_shadow_rejected);
        return 0;
    }
    *end = ns_to_timespec64(deadline);
    atomic64_inc(&cm_compat_waits);
    return 0;
}
NOKPROBE_SYMBOL(cm_epoll_enter);

static int cm_poll_enter(struct kprobe *probe, struct pt_regs *regs)
{
    struct timespec64 *end = (struct timespec64 *)regs->regs[2];
    s64 now = ktime_get(), deadline;
    struct cm_shadow_state state = cm_current_shadow_state();

    /* Both implementations receive a kernel-local physical absolute timeout.
     * restart_poll has saved this already-converted deadline. */
    if (!state.active || !end || (!end->tv_sec && !end->tv_nsec) ||
        task_pt_regs(current)->syscallno ==
            (compat_user_mode(task_pt_regs(current)) ? 0 : __NR_restart_syscall))
        return 0;
    if (!timespec64_valid(end) ||
        !cm_inverse_deadline(&state, timespec64_to_ns(end), now, now, false,
                             &deadline)) {
        atomic64_inc(&cm_wait_rejected);
        atomic64_inc(&cm_shadow_rejected);
        if (atomic64_read(&cm_wait_rejected) <= 16)
            pr_warn("madeinheaven: rejected %s sec=%lld nsec=%ld now=%lld rate=%lld/%llu\n",
                    probe->symbol_name, end->tv_sec, end->tv_nsec, now,
                    state.numerator, state.denominator);
        return 0;
    }
    *end = ns_to_timespec64(deadline);
    atomic64_inc(&cm_compat_waits);
    return 0;
}
NOKPROBE_SYMBOL(cm_poll_enter);

static int cm_poll_finish_enter(struct kprobe *probe, struct pt_regs *regs)
{
    struct timespec64 *end = (struct timespec64 *)regs->regs[0];
    s64 now = ktime_get(), remaining, scaled;
    struct cm_shadow_state state = cm_current_shadow_state();

    if (!state.active || !regs->regs[1] || !end ||
        (!end->tv_sec && !end->tv_nsec))
        return 0;
    /* Convert the native remaining duration back to virtual units directly;
     * swapping a zero numerator into the denominator would be undefined. */
    if (!timespec64_valid(end) ||
        check_sub_overflow(timespec64_to_ns(end), now, &remaining) ||
        !cm_forward_delta(max_t(s64, remaining, 0), state.numerator,
                           state.denominator, &scaled)) {
        atomic64_inc(&cm_wait_rejected);
        atomic64_inc(&cm_shadow_rejected);
        if (atomic64_read(&cm_wait_rejected) <= 16)
            pr_warn("madeinheaven: rejected %s sec=%lld nsec=%ld now=%lld rate=%lld/%llu\n",
                    probe->symbol_name, end->tv_sec, end->tv_nsec, now,
                    state.numerator, state.denominator);
        return 0;
    }
    *end = ns_to_timespec64(ktime_add_safe(now, max_t(s64, scaled, 0)));
    return 0;
}
NOKPROBE_SYMBOL(cm_poll_finish_enter);

static struct kprobe cm_wait_probes[] = {
    { .symbol_name = "do_nanosleep", .pre_handler = cm_nanosleep_enter },
    { .symbol_name = "do_epoll_wait", .pre_handler = cm_epoll_enter },
    { .symbol_name = "do_sys_poll", .pre_handler = cm_poll_enter },
    { .symbol_name = "do_select", .pre_handler = cm_poll_enter },
    { .symbol_name = "poll_select_finish", .pre_handler = cm_poll_finish_enter },
};
static unsigned int cm_posix_count, cm_wait_count;

static unsigned long cm_compat_missed(void)
{
    unsigned long missed = 0;
    unsigned int i;

    for (i = 0; i < cm_posix_count; i++)
        missed += READ_ONCE(cm_posix_probes[i].nmissed) +
                  READ_ONCE(cm_posix_probes[i].kp.nmissed);
    for (i = 0; i < cm_wait_count; i++)
        missed += READ_ONCE(cm_wait_probes[i].nmissed);
    for (i = 0; i < cm_timeval_count; i++)
        missed += READ_ONCE(cm_timeval_probes[i].nmissed) +
                  READ_ONCE(cm_timeval_probes[i].kp.nmissed);
    for (i = 0; i < cm_futex_probe_count; i++)
        missed += READ_ONCE(cm_futex_probes[i].nmissed) +
                  READ_ONCE(cm_futex_probes[i].kp.nmissed);
    missed += READ_ONCE(cm_property_probe.nmissed) +
              READ_ONCE(cm_property_probe.kp.nmissed);
    return missed;
}

static void cm_compat_stop(void)
{
    while (cm_futex_probe_count)
        unregister_kretprobe(&cm_futex_probes[--cm_futex_probe_count]);
    hash_init(cm_futex_calls);
    while (cm_timeval_count)
        unregister_kretprobe(&cm_timeval_probes[--cm_timeval_count]);
    while (cm_wait_count)
        unregister_kprobe(&cm_wait_probes[--cm_wait_count]);
    while (cm_posix_count)
        unregister_kretprobe(&cm_posix_probes[--cm_posix_count]);
    cm_ipc_stop();
}

static int cm_compat_start(void)
{
    int result;

    result = cm_ipc_start();
    if (result)
        return result;
    while (cm_futex_probe_count < ARRAY_SIZE(cm_futex_probes)) {
        result = register_kretprobe(&cm_futex_probes[cm_futex_probe_count]);
        if (result)
            goto failed;
        cm_futex_probe_count++;
    }
    while (cm_posix_count < ARRAY_SIZE(cm_posix_probes)) {
        result = register_kretprobe(&cm_posix_probes[cm_posix_count]);
        if (result)
            goto failed;
        cm_posix_count++;
    }
    while (cm_wait_count < ARRAY_SIZE(cm_wait_probes)) {
        result = register_kprobe(&cm_wait_probes[cm_wait_count]);
        if (result)
            goto failed;
        cm_wait_count++;
    }
    while (cm_timeval_count < ARRAY_SIZE(cm_timeval_probes)) {
        result = register_kretprobe(&cm_timeval_probes[cm_timeval_count]);
        if (result)
            goto failed;
        cm_timeval_count++;
    }
    return 0;
failed:
    pr_err("madeinheaven: compatibility hook failed: %d (clocks=%u waits=%u)\n",
           result, cm_posix_count, cm_wait_count);
    cm_compat_stop();
    return result;
}

#endif
