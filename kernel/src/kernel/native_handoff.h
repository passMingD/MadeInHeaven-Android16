/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MADEINHEAVEN_NATIVE_HANDOFF_H
#define MADEINHEAVEN_NATIVE_HANDOFF_H

#include <linux/clockchips.h>
#include <linux/hash.h>
#include <linux/posix-timers.h>
#include <linux/stop_machine.h>
#include <linux/vmalloc.h>

/* Private layouts are checked against this kernel's live symbol sizes. */
struct cm_native_core {
    seqcount_raw_spinlock_t seq;
    struct timekeeper tk;
};

struct cm_native_tick_device {
    struct clock_event_device *device;
    int mode;
};

struct cm_native_tick_sched {
    unsigned long flags;
    unsigned int stalled_jiffies;
    unsigned long last_tick_jiffies;
    struct hrtimer sched_timer;
    ktime_t last_tick, next_tick;
    unsigned long idle_jiffies;
    ktime_t idle_waketime;
    unsigned int got_idle_tick;
    seqcount_t idle_sleeptime_seq;
    ktime_t idle_entrytime;
    unsigned long last_jiffies;
    u64 timer_expires_base, timer_expires, next_timer;
    ktime_t idle_expires;
    unsigned long idle_calls, idle_sleeps;
    ktime_t idle_exittime, idle_sleeptime, iowait_sleeptime;
    atomic_t tick_dep_mask;
    unsigned long check_clocks;
};

struct cm_native_alarm_base {
    spinlock_t lock;
    struct timerqueue_head timerqueue;
    ktime_t (*get_ktime)(void);
    void (*get_timespec)(struct timespec64 *);
    clockid_t base_clockid;
};

struct cm_native_patch {
    u64 *address;
    u64 before, after;
};

#define CM_NATIVE_PATCH_BITS 16
#define CM_NATIVE_PATCH_COUNT (1U << CM_NATIVE_PATCH_BITS)
struct cm_native_transaction {
    struct cm_native_patch *patch;
    s64 delta;
    unsigned int used, timers, alarms, timerfds;
    bool apply;
};

static struct cm_native_core *cm_native_core;
static raw_spinlock_t *cm_native_time_lock;
static unsigned long *cm_native_percpu;
static unsigned long cm_native_hrtimers, cm_native_tick_sched, cm_native_tick_devices;
static struct cm_native_tick_device *cm_native_broadcast;
static struct cm_native_alarm_base *cm_native_alarms;
static ktime_t *cm_native_next_tick, *cm_native_last_jiffies;
static unsigned long cm_native_update_address, cm_native_size_address;
static unsigned long cm_native_restart_sleep, cm_native_restart_sleep_cfi;
static int cm_native_ready, cm_native_result = -EINPROGRESS;
static u64 cm_native_commits;
static s64 cm_native_last_delta;
static unsigned int cm_native_last_points, cm_native_last_timers, cm_native_last_alarms;
static unsigned int cm_native_last_timerfds;
static unsigned int cm_native_stage;

static bool __nocfi cm_native_size(const char *name, size_t size)
{
    int (*lookup)(unsigned long, unsigned long *, unsigned long *) =
        (void *)cm_native_size_address;
    unsigned long address = cm_lookup(name), actual = 0, offset = 0;

    return address && lookup(address, &actual, &offset) && !offset && actual == size;
}

static void __nocfi cm_native_publish(struct timekeeper *tk)
{
    void (*update)(struct timekeeper *, unsigned int) = (void *)cm_native_update_address;

    /* TK_MIRROR | TK_CLOCK_WAS_SET; leave NTP state and the date untouched. */
    update(tk, 2U | 4U);
}

static int cm_native_prepare(void)
{
    cm_native_size_address = cm_lookup("kallsyms_lookup_size_offset");
    cm_native_core = (void *)cm_lookup("tk_core");
    cm_native_time_lock = (void *)cm_lookup("timekeeper_lock");
    cm_native_percpu = (void *)cm_lookup("__per_cpu_offset");
    cm_native_hrtimers = cm_lookup("hrtimer_bases");
    cm_native_tick_sched = cm_lookup("tick_cpu_sched");
    cm_native_tick_devices = cm_lookup("tick_cpu_device");
    cm_native_broadcast = (void *)cm_lookup("tick_broadcast_device");
    cm_native_alarms = (void *)cm_lookup("alarm_bases");
    cm_native_next_tick = (void *)cm_lookup("tick_next_period");
    cm_native_last_jiffies = (void *)cm_lookup("last_jiffies_update");
    cm_native_update_address = cm_lookup("timekeeping_update");
    cm_native_restart_sleep = cm_lookup("hrtimer_nanosleep_restart");
    cm_native_restart_sleep_cfi = cm_lookup("hrtimer_nanosleep_restart.cfi_jt");
    if (!cm_native_size_address || !cm_native_time_lock || !cm_native_percpu ||
        !cm_native_core || !cm_native_hrtimers || !cm_native_tick_sched ||
        !cm_native_tick_devices || !cm_native_broadcast || !cm_native_alarms ||
        !cm_native_next_tick || !cm_native_last_jiffies || !cm_native_update_address)
        return -ENOENT;
    if (!cm_native_size("tk_core", sizeof(*cm_native_core)) ||
        !cm_native_size("hrtimer_bases", sizeof(struct hrtimer_cpu_base)) ||
        !cm_native_size("tick_cpu_sched", sizeof(struct cm_native_tick_sched)) ||
        !cm_native_size("tick_cpu_device", sizeof(struct cm_native_tick_device)) ||
        !cm_native_size("alarm_bases", ALARM_NUMTYPE * sizeof(*cm_native_alarms))) {
        pr_err("madeinheaven: native layout mismatch core=%zu hrtimer=%zu tick=%zu device=%zu alarm=%zu\n",
               sizeof(*cm_native_core), sizeof(struct hrtimer_cpu_base),
               sizeof(struct cm_native_tick_sched), sizeof(struct cm_native_tick_device),
               ALARM_NUMTYPE * sizeof(*cm_native_alarms));
        return -ELIBBAD;
    }
    return 0;
}

/* Collect first, then apply. Shared timerfds and queued timers are patched once. */
static int cm_native_set(struct cm_native_transaction *tx, void *address, u64 value)
{
    unsigned int at = hash_long((unsigned long)address, CM_NATIVE_PATCH_BITS);
    unsigned int count;

    for (count = 0; count < CM_NATIVE_PATCH_COUNT; count++) {
        struct cm_native_patch *patch = &tx->patch[at];

        if (patch->address == address)
            return patch->after == value ? 0 : -EUCLEAN;
        if (!patch->address) {
            patch->address = address;
            patch->before = READ_ONCE(*(u64 *)address);
            patch->after = value;
            tx->used++;
            return 0;
        }
        at = (at + 1) & (CM_NATIVE_PATCH_COUNT - 1);
    }
    return -ENOSPC;
}

static int cm_native_shift(struct cm_native_transaction *tx, void *address,
                           s64 delta, bool empty_zero)
{
    s64 value = READ_ONCE(*(s64 *)address), result;

    if (value == KTIME_MAX || (empty_zero && !value))
        return 0;
    if (check_add_overflow(value, delta, &result))
        return -ERANGE;
    return cm_native_set(tx, address, result);
}

static bool cm_native_runtime(clockid_t clock)
{
    return clock == CLOCK_MONOTONIC || clock == CLOCK_BOOTTIME;
}

static int cm_native_timer(struct cm_native_transaction *tx, struct hrtimer *timer)
{
    int result;

    if (!timer->base || !cm_native_runtime(timer->base->clockid))
        return 0;
    result = cm_native_shift(tx, &timer->node.expires, tx->delta, !hrtimer_is_queued(timer));
    if (!result)
        result = cm_native_shift(tx, &timer->_softexpires, tx->delta, !hrtimer_is_queued(timer));
    return result;
}

static int cm_native_collect(struct cm_native_transaction *tx)
{
    struct task_struct *task, *thread;
    struct rb_node *node;
    unsigned int cpu, i;
    int result;

#define CM_NATIVE_TRY(expression) do { result = (expression); if (result) return result; } while (0)
#define CM_NATIVE_MOVE(address, zero) CM_NATIVE_TRY(cm_native_shift(tx, address, tx->delta, zero))
    CM_NATIVE_MOVE(cm_native_next_tick, false);
    CM_NATIVE_MOVE(cm_native_last_jiffies, false);
    for_each_possible_cpu(cpu) {
        struct hrtimer_cpu_base *base = (void *)(cm_native_hrtimers + cm_native_percpu[cpu]);
        struct cm_native_tick_sched *tick = (void *)(cm_native_tick_sched + cm_native_percpu[cpu]);
        struct cm_native_tick_device *device = (void *)(cm_native_tick_devices + cm_native_percpu[cpu]);

        cm_native_stage = 100 + cpu;
        if (base->cpu != cpu)
            return -ELIBBAD;
        for (i = 0; i < HRTIMER_MAX_CLOCK_BASES; i++) {
            struct hrtimer_clock_base *clock = &base->clock_base[i];

            cm_native_stage = 1000 + cpu * HRTIMER_MAX_CLOCK_BASES + i;
            if (clock->cpu_base != base || clock->index != i || clock->running)
                return -EBUSY;
            if (clock->clockid == CLOCK_REALTIME || clock->clockid == CLOCK_TAI)
                CM_NATIVE_TRY(cm_native_shift(tx, &clock->offset, -tx->delta, false));
            for (node = rb_first_cached(&clock->active.rb_root); node; node = rb_next(node)) {
                struct hrtimer *timer = rb_entry(node, struct hrtimer, node.node);

                if (timer->base != clock || !hrtimer_is_queued(timer))
                    return -EUCLEAN;
                CM_NATIVE_TRY(cm_native_timer(tx, timer));
                tx->timers++;
            }
        }
        CM_NATIVE_MOVE(&base->expires_next, true);
        CM_NATIVE_MOVE(&base->softirq_expires_next, true);
        CM_NATIVE_TRY(cm_native_timer(tx, &tick->sched_timer));
        CM_NATIVE_MOVE(&tick->last_tick, true);
        CM_NATIVE_MOVE(&tick->next_tick, true);
        CM_NATIVE_MOVE(&tick->idle_entrytime, true);
        CM_NATIVE_MOVE(&tick->idle_waketime, true);
        CM_NATIVE_MOVE(&tick->idle_exittime, true);
        CM_NATIVE_MOVE(&tick->timer_expires, true);
        CM_NATIVE_MOVE(&tick->timer_expires_base, true);
        CM_NATIVE_MOVE(&tick->idle_expires, true);
        if (device->device)
            CM_NATIVE_MOVE(&device->device->next_event, true);
    }
    if (cm_native_broadcast->device)
        CM_NATIVE_MOVE(&cm_native_broadcast->device->next_event, true);
    cm_native_stage = 2000;
    if (cm_native_alarms[ALARM_BOOTTIME].base_clockid != CLOCK_BOOTTIME)
        return -ELIBBAD;
    for (node = rb_first_cached(&cm_native_alarms[ALARM_BOOTTIME].timerqueue.rb_root);
         node; node = rb_next(node)) {
        struct alarm *alarm = rb_entry(node, struct alarm, node.node);

        if (alarm->type != ALARM_BOOTTIME)
            return -EUCLEAN;
        CM_NATIVE_MOVE(&alarm->node.expires, false);
        CM_NATIVE_TRY(cm_native_timer(tx, &alarm->timer));
        tx->alarms++;
    }
    /* All CPUs are stopped, so descriptor tables and process lists are stable. */
    for_each_process(task) {
        struct files_struct *files = task->files;
        struct k_itimer *posix;

        cm_native_stage = 3000;
        if (task->signal) {
            CM_NATIVE_TRY(cm_native_timer(tx, &task->signal->real_timer));
            hlist_for_each_entry(posix, &task->signal->posix_timers, list) {
                if (posix->it_clock == CLOCK_REALTIME || cm_native_runtime(posix->it_clock) ||
                    posix->it_clock == CLOCK_TAI) {
                    CM_NATIVE_TRY(cm_native_timer(tx, &posix->it.real.timer));
                } else if (posix->it_clock == CLOCK_BOOTTIME_ALARM) {
                    CM_NATIVE_MOVE(&posix->it.alarm.alarmtimer.node.expires, true);
                    CM_NATIVE_TRY(cm_native_timer(tx, &posix->it.alarm.alarmtimer.timer));
                }
            }
        }
        for_each_thread(task, thread) {
            unsigned long restart = (unsigned long)thread->restart_block.fn;

            if ((restart == cm_native_restart_sleep || restart == cm_native_restart_sleep_cfi) &&
                cm_native_runtime(thread->restart_block.nanosleep.clockid))
                CM_NATIVE_MOVE(&thread->restart_block.nanosleep.expires, true);
        }
        if (files) {
            struct fdtable *table = files_fdtable(files);
            unsigned int fd;

            for_each_set_bit(fd, table->open_fds, table->max_fds) {
                struct file *file = rcu_dereference_raw(table->fd[fd]);
                struct cm_timerfd_ctx *ctx;

                if (!file || file->f_op != cm_timerfd_fops)
                    continue;
                ctx = file->private_data;
                if (cm_timerfd_alarm(ctx)) {
                    if (ctx->clockid == CLOCK_BOOTTIME_ALARM)
                        CM_NATIVE_MOVE(&ctx->t.alarm.node.expires, true);
                    CM_NATIVE_TRY(cm_native_timer(tx, &ctx->t.alarm.timer));
                } else
                    CM_NATIVE_TRY(cm_native_timer(tx, &ctx->t.tmr));
                CM_NATIVE_TRY(cm_native_shift(tx, &ctx->moffs, -tx->delta, true));
                tx->timerfds++;
            }
        }
    }
#undef CM_NATIVE_MOVE
#undef CM_NATIVE_TRY
    cm_native_stage = 4000;
    return 0;
}

static int cm_native_commit(void *argument)
{
    struct cm_native_transaction *tx = argument;
    struct timekeeper *tk = &cm_native_core->tk;
    struct timespec64 wtm, delta;
    struct cm_shadow_state old = cm_shadow_snapshot();
    unsigned long flags;
    unsigned int i, bucket;
    s64 now = ktime_get(), remainder, raw_nsec, raw_seconds;
    s32 delta_remainder;
    struct cm_timerfd_record *record;
    int result;

    if (!cm_shadow_offset(&old, now, &tx->delta) || tx->delta == S64_MIN ||
        check_add_overflow(now, tx->delta, &now) || now < 0)
        return -ERANGE;
    cm_native_stage = 1;
    if (tk->tkr_raw.shift > 32)
        return -ELIBBAD;
    cm_native_stage = 2;
    /* timespec64_to_ns saturates negative seconds in this Android kernel. */
    if ((__int128)tk->offs_real + (__int128)tk->wall_to_monotonic.tv_sec * NSEC_PER_SEC +
        tk->wall_to_monotonic.tv_nsec != 0)
        return -ELIBBAD;
    cm_native_stage = 3;
    if (tk->tkr_mono.clock != cm_shared_clocksource)
        return -ELIBBAD;
    result = cm_native_collect(tx);
    if (result)
        return result;
    delta = ns_to_timespec64(tx->delta);
    wtm = timespec64_add(tk->wall_to_monotonic, delta);
    raw_seconds = div_s64_rem(tx->delta, NSEC_PER_SEC, &delta_remainder);
    raw_nsec = (s64)tk->tkr_raw.xtime_nsec + (s64)delta_remainder * (1LL << tk->tkr_raw.shift);
    remainder = (s64)NSEC_PER_SEC << tk->tkr_raw.shift;
    if (raw_nsec < 0) { raw_nsec += remainder; raw_seconds--; }
    else if (raw_nsec >= remainder) { raw_nsec -= remainder; raw_seconds++; }
    if ((__int128)tk->raw_sec + raw_seconds < 0 ||
        (__int128)tk->raw_sec + raw_seconds > KTIME_SEC_MAX)
        return -ERANGE;
    if (check_sub_overflow(tk->offs_real, tx->delta, &remainder))
        return -ERANGE;
    if (!tx->apply)
        return 0;
    /* No mutation occurs until every candidate deadline has passed validation. */
    raw_spin_lock_irqsave(cm_native_time_lock, flags);
    write_seqcount_begin(&cm_native_core->seq);
    for (i = 0; i < CM_NATIVE_PATCH_COUNT; i++)
        if (tx->patch[i].address)
            WRITE_ONCE(*tx->patch[i].address, tx->patch[i].after);
    tk->wall_to_monotonic = wtm;
    tk->offs_real -= tx->delta;
    tk->offs_tai -= tx->delta;
    tk->raw_sec += raw_seconds;
    tk->tkr_raw.xtime_nsec = raw_nsec;
    cm_native_publish(tk);
    write_seqcount_end(&cm_native_core->seq);
    raw_spin_unlock_irqrestore(cm_native_time_lock, flags);
    raw_spin_lock_irqsave(&cm_shadow_lock, flags);
    write_seqcount_begin(&cm_shadow_seq);
    cm_shadow_state.anchor_ns = now;
    cm_shadow_state.offset_ns = 0;
    cm_shadow_state.active = false;
    cm_shadow_state.wallclock_anchor_ns = now;
    cm_shadow_state.wallclock_offset_ns = 0;
    cm_shadow_state.wallclock_epoch_ns = now;
    cm_shadow_state.generation++;
    cm_shadow_state.wallclock_generation++;
    write_seqcount_end(&cm_shadow_seq);
    raw_spin_unlock_irqrestore(&cm_shadow_lock, flags);
    hash_for_each(cm_timerfds, bucket, record, node) {
        record->mapping_anchor_ns = now;
        record->mapping_offset_ns = 0;
        record->numerator = record->denominator = 1;
        record->real_deadline = cm_wallclock(record->ctx->clockid) &&
            (record->ctx->settime_flags & TFD_TIMER_ABSTIME);
    }
    cm_wallclock_last_notify = now;
    return 0;
}

/* Called before unregistering hooks; the hardware clock and date stay intact. */
static int cm_native_run(bool apply)
{
    struct cm_native_transaction tx = { .apply = apply };
    int result, attempt;

    mutex_lock(&cm_shadow_control);
    result = cm_native_ready;
    if (result)
        goto done;
    if (apply) {
        result = cm_shadow_change(1, 1);
        if (result)
            goto done;
        result = cm_wallclock_change(true, false);
        if (!result)
            result = cm_wallclock_change(true, true);
        if (result)
            goto done;
    }
    tx.patch = vzalloc(array_size(CM_NATIVE_PATCH_COUNT, sizeof(*tx.patch)));
    if (!tx.patch) {
        result = -ENOMEM;
        goto done;
    }
    for (attempt = 0; attempt < 8; attempt++) {
        memset(tx.patch, 0, array_size(CM_NATIVE_PATCH_COUNT, sizeof(*tx.patch)));
        tx.used = tx.timers = tx.alarms = tx.timerfds = 0;
        result = stop_machine(cm_native_commit, &tx, NULL);
        if (result != -EBUSY)
            break;
        usleep_range(1000, 2000);
    }
    cm_native_last_delta = tx.delta;
    cm_native_last_points = tx.used;
    cm_native_last_timers = tx.timers;
    cm_native_last_alarms = tx.alarms;
    cm_native_last_timerfds = tx.timerfds;
    if (!result && apply)
        cm_native_commits++;
    vfree(tx.patch);
done:
    cm_native_result = result;
    mutex_unlock(&cm_shadow_control);
    pr_info("madeinheaven: native handoff apply=%u result=%d delta=%lld points=%u timers=%u alarms=%u timerfds=%u stage=%u\n",
            apply, result, cm_native_last_delta, cm_native_last_points, cm_native_last_timers,
            cm_native_last_alarms, cm_native_last_timerfds, cm_native_stage);
    return result;
}

static int cm_native_handoff(void)
{
    return cm_native_run(true);
}

static int cm_native_status(char *buffer, size_t size)
{
    return scnprintf(buffer, size,
        "native_handoff_ready=%u\nnative_handoff_result=%d\nnative_handoff_commits=%llu\n"
        "native_handoff_delta_ns=%lld\nnative_handoff_points=%u\nnative_handoff_timers=%u\n"
        "native_handoff_alarms=%u\nnative_handoff_timerfds=%u\nnative_handoff_stage=%u\n",
        !cm_native_ready, cm_native_result, cm_native_commits, cm_native_last_delta,
        cm_native_last_points, cm_native_last_timers, cm_native_last_alarms, cm_native_last_timerfds,
        cm_native_stage);
}
#endif
