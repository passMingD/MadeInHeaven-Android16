/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MADEINHEAVEN_VDSO_SHADOW_H
#define MADEINHEAVEN_VDSO_SHADOW_H

#include <linux/atomic.h>
#include <linux/clocksource.h>
#include <linux/delay.h>
#include <linux/kprobes.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/overflow.h>
#include <linux/seqlock.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/timekeeper_internal.h>
#include <linux/workqueue.h>
#include "rate_math.h"

struct cm_shadow_segment;
struct cm_shadow_state {
    s64 anchor_ns;
    s64 offset_ns;
    s64 numerator;
    u64 denominator;
    s64 wallclock_anchor_ns;
    s64 wallclock_offset_ns;
    s64 wallclock_epoch_ns;
    u64 wallclock_generation;
    bool wallclock_real;
    bool active;
    bool recovering;
    u64 generation;
    const struct cm_shadow_segment *previous;
};

/* Immutable history remains alive until every timestamp probe is removed. */
struct cm_shadow_segment {
    struct cm_shadow_state state;
};

static DEFINE_RAW_SPINLOCK(cm_shadow_lock);
static DEFINE_MUTEX(cm_shadow_control);
static seqcount_t cm_shadow_seq = SEQCNT_ZERO(cm_shadow_seq);
static struct cm_shadow_state cm_shadow_state = {
    .numerator = 1,
    .denominator = 1,
    .wallclock_real = true,
};
static long cm_initial_offset_ns;
module_param_named(initial_offset_ns, cm_initial_offset_ns, long, 0400);
MODULE_PARM_DESC(initial_offset_ns, "Carry the previous instance's runtime offset across a live replacement");
static atomic64_t cm_shadow_entries = ATOMIC64_INIT(0);
static atomic64_t cm_shadow_mapped = ATOMIC64_INIT(0);
static atomic64_t cm_shadow_returns = ATOMIC64_INIT(0);
static atomic64_t cm_shadow_rejected = ATOMIC64_INIT(0);
static bool cm_shadow_registered;
static s64 cm_clock_real_offset;
static s64 cm_clock_boot_offset;
static s64 cm_clock_tai_offset;
static bool cm_coarse_valid;
static bool cm_wallclock_notify_pending = true;
static struct clocksource *cm_shared_clocksource;
static enum vdso_clock_mode cm_original_vdso_mode;
static atomic64_t cm_publish_rejected = ATOMIC64_INIT(0);
static void cm_device_retime(void);
static int cm_ui_request_unload(void);
static void cm_ui_cancel_unload(void);

static bool cm_wallclock(clockid_t clock)
{
    return clock == CLOCK_REALTIME || clock == CLOCK_REALTIME_COARSE ||
           clock == CLOCK_REALTIME_ALARM || clock == CLOCK_TAI;
}

static void cm_shadow_recover_work(struct work_struct *work);
static DECLARE_DELAYED_WORK(cm_shadow_work, cm_shadow_recover_work);

static struct cm_shadow_state cm_shadow_snapshot(void)
{
    struct cm_shadow_state state;
    unsigned int seq;

    do {
        seq = read_seqcount_begin(&cm_shadow_seq);
        state = cm_shadow_state;
    } while (read_seqcount_retry(&cm_shadow_seq, seq));
    return state;
}

static bool cm_shadow_offset(const struct cm_shadow_state *state, s64 real_ns,
                             s64 *offset)
{
    s64 elapsed, scaled;
    __int128 mapped_offset;

    if (check_sub_overflow(real_ns, state->anchor_ns, &elapsed) ||
        !cm_forward_delta(elapsed, state->numerator, state->denominator, &scaled))
        return false;
    mapped_offset = (__int128)state->offset_ns + scaled - elapsed;
    if (mapped_offset < S64_MIN || mapped_offset > S64_MAX)
        return false;
    *offset = mapped_offset;
    return true;
}

static struct cm_shadow_state cm_shadow_at(struct cm_shadow_state state, s64 ns)
{
    while (ns < state.anchor_ns && state.previous)
        state = state.previous->state;
    return state;
}

static bool cm_shadow_offset_at(struct cm_shadow_state state, s64 ns, s64 *offset)
{
    state = cm_shadow_at(state, ns);
    return cm_shadow_offset(&state, ns, offset);
}

static struct cm_shadow_state cm_physical_state(struct cm_shadow_state state)
{
    state.numerator = state.denominator = 1;
    state.offset_ns = 0;
    state.wallclock_offset_ns = 0;
    state.wallclock_real = true;
    state.active = false;
    state.recovering = false;
    state.previous = NULL;
    return state;
}

/* Present the independent calendar mapping to existing deadline arithmetic. */
static struct cm_shadow_state cm_wallclock_state(struct cm_shadow_state state)
{
    state.generation = state.wallclock_generation;
    state.anchor_ns = state.wallclock_anchor_ns;
    state.offset_ns = state.wallclock_offset_ns;
    if (state.wallclock_real)
        state.numerator = state.denominator = 1;
    state.active = !cm_rate_is_one(state.numerator, state.denominator) || state.offset_ns;
    state.previous = NULL;
    return state;
}

static bool cm_wallclock_offset(const struct cm_shadow_state *state, s64 ns,
                                s64 *offset)
{
    struct cm_shadow_state calendar;

    calendar = cm_wallclock_state(*state);
    return cm_shadow_offset(&calendar, ns, offset);
}

static bool cm_wallclock_offset_at(struct cm_shadow_state state, s64 ns, s64 *offset)
{
    /* A reset starts a new date epoch. Coarse samples from before it must not
     * recover the discarded offset through the runtime segment history. */
    if (ns < state.wallclock_epoch_ns) {
        *offset = 0;
        return true;
    }
    while (ns < state.wallclock_anchor_ns && state.previous)
        state = state.previous->state;
    return cm_wallclock_offset(&state, ns, offset);
}

/* Called with cm_shadow_control held, outside timekeeping's write section. */
static int cm_shadow_change(s64 numerator, u64 denominator)
{
    unsigned long flags;
    s64 now, offset, calendar_offset = 0;
    struct cm_shadow_state old;
    struct cm_shadow_segment *segment;

    if (numerator < 0 || !denominator)
        return -EINVAL;
    segment = kmalloc(sizeof(*segment), GFP_KERNEL);
    if (!segment)
        return -ENOMEM;
    raw_spin_lock_irqsave(&cm_shadow_lock, flags);
    write_seqcount_begin(&cm_shadow_seq);
    /* Readers must not observe the old slope beyond the new segment's anchor. */
    now = ktime_get();
    old = cm_shadow_state;
    if (!cm_shadow_offset(&old, now, &offset) ||
        !cm_wallclock_offset(&old, now, &calendar_offset)) {
        write_seqcount_end(&cm_shadow_seq);
        raw_spin_unlock_irqrestore(&cm_shadow_lock, flags);
        kfree(segment);
        return -ERANGE;
    }
    segment->state = old;
    cm_shadow_state.offset_ns = offset;
    cm_shadow_state.anchor_ns = now;
    cm_shadow_state.numerator = numerator;
    cm_shadow_state.denominator = denominator;
    cm_shadow_state.wallclock_anchor_ns = now;
    cm_shadow_state.wallclock_offset_ns = calendar_offset;
    cm_shadow_state.wallclock_generation++;
    cm_shadow_state.active = !cm_rate_is_one(numerator, denominator) || offset;
    cm_shadow_state.recovering = false;
    cm_shadow_state.generation++;
    cm_shadow_state.previous = segment;
    write_seqcount_end(&cm_shadow_seq);
    raw_spin_unlock_irqrestore(&cm_shadow_lock, flags);
    /* One cache refresh completes a slope change, including restore-to-one.
     * Periodic date corrections are unnecessary once both clocks run alike. */
    if (old.wallclock_real &&
        (old.numerator != numerator || old.denominator != denominator))
        WRITE_ONCE(cm_wallclock_notify_pending, true);
    cm_device_retime();
    if (!cm_rate_is_one(numerator, denominator) || offset)
        mod_delayed_work(system_wq, &cm_shadow_work, msecs_to_jiffies(10));
    return 0;
}

/* Date changes never reanchor or reset the monotonic/runtime mapping. */
static int cm_wallclock_change(bool real, bool reset)
{
    unsigned long flags;
    s64 now, offset = 0;
    struct cm_shadow_segment *segment = kmalloc(sizeof(*segment), GFP_KERNEL);

    if (!segment)
        return -ENOMEM;

    raw_spin_lock_irqsave(&cm_shadow_lock, flags);
    if (!reset && cm_shadow_state.wallclock_real == real) {
        raw_spin_unlock_irqrestore(&cm_shadow_lock, flags);
        kfree(segment);
        return 0;
    }
    write_seqcount_begin(&cm_shadow_seq);
    now = ktime_get();
    if (!reset && !cm_wallclock_offset(&cm_shadow_state, now, &offset)) {
        write_seqcount_end(&cm_shadow_seq);
        raw_spin_unlock_irqrestore(&cm_shadow_lock, flags);
        kfree(segment);
        return -ERANGE;
    }
    segment->state = cm_shadow_state;
    cm_shadow_state.wallclock_anchor_ns = now;
    cm_shadow_state.wallclock_offset_ns = offset;
    if (reset)
        cm_shadow_state.wallclock_epoch_ns = now;
    if (!reset)
        cm_shadow_state.wallclock_real = real;
    cm_shadow_state.wallclock_generation++;
    cm_shadow_state.previous = segment;
    write_seqcount_end(&cm_shadow_seq);
    raw_spin_unlock_irqrestore(&cm_shadow_lock, flags);
    WRITE_ONCE(cm_wallclock_notify_pending, true);
    cm_device_retime();
    mod_delayed_work(system_wq, &cm_shadow_work, msecs_to_jiffies(10));
    return 0;
}

static void cm_shadow_recover_work(struct work_struct *work)
{
    struct cm_shadow_state state;
    bool again;

    mutex_lock(&cm_shadow_control);
    state = cm_shadow_snapshot();
    cm_device_retime();
    again = state.active || state.wallclock_real ||
            READ_ONCE(cm_wallclock_notify_pending);
    if (again)
        mod_delayed_work(system_wq, &cm_shadow_work,
                         msecs_to_jiffies(state.active ? 10 : 1000));
    mutex_unlock(&cm_shadow_control);
}

static int cm_shadow_enter(struct kprobe *probe, struct pt_regs *regs)
{
    struct timekeeper *real = (struct timekeeper *)regs->regs[0];

    /* timekeeping calls here with its seqcount write section open. Return
     * probes acquire a shared hash lock also held by handlers that read that
     * seqcount, so this publisher must remain an entry-only kprobe. It must
     * not wait for cm_shadow_seq either: its writer samples ktime_get(). */
    atomic64_inc(&cm_shadow_entries);
    if (!cm_shared_clocksource) {
        cm_original_vdso_mode = READ_ONCE(real->tkr_mono.clock->vdso_clock_mode);
        cm_shared_clocksource = real->tkr_mono.clock;
        WRITE_ONCE(cm_shared_clocksource->vdso_clock_mode, VDSO_CLOCKMODE_NONE);
    }
    WRITE_ONCE(cm_clock_real_offset, real->offs_real);
    WRITE_ONCE(cm_clock_boot_offset, real->offs_boot);
    WRITE_ONCE(cm_clock_tai_offset, real->offs_tai);

    WRITE_ONCE(real->tkr_mono.clock->vdso_clock_mode, VDSO_CLOCKMODE_NONE);
    /* Every supported vDSO clock takes the syscall gate. Keep its backing
     * data physical: unsigned clock multipliers cannot represent zero/reverse. */
    if (READ_ONCE(cm_shadow_state.active))
        atomic64_inc(&cm_shadow_mapped);
    WRITE_ONCE(cm_coarse_valid, true);
    atomic64_inc(&cm_shadow_returns);
    return 0;
}
NOKPROBE_SYMBOL(cm_shadow_enter);

static struct kprobe cm_shadow_probe = {
    .symbol_name = "update_vsyscall",
    .pre_handler = cm_shadow_enter,
};

#include "ui_bridge.h"
#include "display_compat.h"
#include "clock_compat.h"
#include "device_compat.h"
#include "audio_service_compat.h"
#include "vdso_gate.h"
#include "native_handoff.h"
#include "ui_lifecycle.h"

static int madeinheaven_shadow_start(void)
{
    int result;
    s64 now = ktime_get(), mapped;

    if (check_add_overflow(now, (s64)cm_initial_offset_ns, &mapped) || mapped < 0)
        return -ERANGE;
    cm_shadow_state.anchor_ns = now;
    cm_shadow_state.wallclock_anchor_ns = now;
    cm_shadow_state.wallclock_epoch_ns = now;
    cm_shadow_state.offset_ns = cm_initial_offset_ns;
    cm_shadow_state.active = cm_initial_offset_ns != 0;

    result = register_kprobe(&cm_shadow_probe);
    if (result)
        return result;
    cm_shadow_registered = true;
    result = cm_display_start();
    if (!result)
        result = cm_compat_start();
    if (!result)
        result = cm_device_start();
    if (!result)
        result = cm_audio_start();
    if (!result)
        result = cm_vdso_gate_start();
    if (!result) {
        cm_native_ready = cm_native_prepare();
        pr_info("madeinheaven: native handoff prepare=%d\n", cm_native_ready);
    }
    if (result) {
        cm_audio_stop();
        cm_device_stop();
        cm_compat_stop();
        cm_display_stop();
        cm_display_release();
        unregister_kprobe(&cm_shadow_probe);
        if (cm_shared_clocksource)
            WRITE_ONCE(cm_shared_clocksource->vdso_clock_mode, cm_original_vdso_mode);
        cm_shadow_registered = false;
    }
    if (!result)
        mod_delayed_work(system_wq, &cm_shadow_work, msecs_to_jiffies(1000));
    return result;
}

static void madeinheaven_shadow_stop(void)
{
    if (cm_shadow_registered) {
        cancel_delayed_work_sync(&cm_shadow_work);
        cm_vdso_gate_stop();
        cm_audio_stop();
        cm_device_stop();
        cm_compat_stop();
        cm_display_stop();
        cm_display_release();
        unregister_kprobe(&cm_shadow_probe);
        if (cm_shared_clocksource)
            WRITE_ONCE(cm_shared_clocksource->vdso_clock_mode, cm_original_vdso_mode);
        cm_shadow_registered = false;
        cm_ui_release();
        while (cm_shadow_state.previous) {
            const struct cm_shadow_segment *segment = cm_shadow_state.previous;

            cm_shadow_state.previous = segment->state.previous;
            kfree(segment);
        }
    }
}

static ssize_t madeinheaven_shadow_read(struct file *file, char __user *buffer,
                                        size_t length, loff_t *position)
{
    struct cm_shadow_state state = cm_shadow_snapshot();
    char status[4096];
    int size;
    s64 offset = 0, calendar_offset = 0, now = ktime_get();
    bool valid = cm_shadow_offset(&state, now, &offset);
    bool calendar_valid = cm_wallclock_offset(&state, now, &calendar_offset);

    size = scnprintf(status, sizeof(status),
                     "backend=vdso-syscall-compat\nscope=vdso-posix-futex-nanosleep-epoll-poll-select-evdev-timerfd\n"
                     "highres_vdso=syscall-fallback\n"
                     "active=%u\nrate=%lld/%llu\noffset_ns=%lld\n"
                     "offset_valid=%u\nentries=%lld\nmapped=%lld\nreturns=%lld\n"
                     "missed=%lu\nrejected=%lld\nrecovering=%u\nunload_ready=%u\n"
                     "unload_guard=0\nrate_limits=nonnegative\nrate_format=s64/u64\n"
                     "restore_policy=rate1_preserve_offset\n"
                     "wallclock_real=%u\nwallclock_offset_ns=%lld\n"
                     "wallclock_offset_valid=%u\nwallclock_reset_policy=date_only_preserve_runtime\n"
                     "wallclock_policy=always_mapped_toggle_preserves_date\n"
                     "posix_mapped=%lld\nwait_mapped=%lld\ncompat_missed=%lu\n"
                     "publish_rejected=%lld\nposix_rejected=%lld\nwait_rejected=%lld\n"
                     "wait_saturated=%lld\n"
                     "time_write_guard=0\ntime_write_blocked=0\n"
                     "clocksource_vdso_mode=%d\noriginal_vdso_mode=%d\n"
                     "coarse_vdso=syscall-gate\nvdso_gate_active=%u\npublish_probe_missed=%lu\n",
                     state.active, state.numerator, state.denominator,
                     offset, valid,
                     atomic64_read(&cm_shadow_entries), atomic64_read(&cm_shadow_mapped),
                     atomic64_read(&cm_shadow_returns), READ_ONCE(cm_shadow_probe.nmissed),
                     atomic64_read(&cm_shadow_rejected), state.recovering,
                     1U, state.wallclock_real, calendar_offset, calendar_valid,
                     atomic64_read(&cm_compat_reads),
                     atomic64_read(&cm_compat_waits), cm_compat_missed(),
                     atomic64_read(&cm_publish_rejected),
                     atomic64_read(&cm_posix_rejected), atomic64_read(&cm_wait_rejected),
                     atomic64_read(&cm_wait_saturated),
                     cm_shared_clocksource ? READ_ONCE(cm_shared_clocksource->vdso_clock_mode) : -1,
                     cm_original_vdso_mode, cm_vdso_gate_active,
                     READ_ONCE(cm_shadow_probe.nmissed));
    size += cm_ipc_status(status + size, sizeof(status) - size);
    size += cm_device_status(status + size, sizeof(status) - size);
    size += cm_audio_status(status + size, sizeof(status) - size);
    size += cm_display_status(status + size, sizeof(status) - size);
    size += cm_ui_status(status + size, sizeof(status) - size);
    size += cm_native_status(status + size, sizeof(status) - size);
    return simple_read_from_buffer(buffer, length, position, status, size);
}

static ssize_t cm_shadow_execute(char *command, size_t length)
{
    char numerator_text[32], denominator_text[32], extra;
    char *text;
    s64 numerator;
    u64 denominator;
    int result;

    text = strim(command);
    if (!strcmp(text, "ui unload cancel")) {
        cm_ui_cancel_unload();
        return length;
    }
    if (!strcmp(text, "unload")) {
        result = cm_ui_request_unload();
        return result ? result : length;
    }
    if (!strcmp(text, "handoff check")) {
        result = cm_native_run(false);
        return result ? result : length;
    }
    if (!strcmp(text, "handoff")) {
        result = cm_native_handoff();
        return result ? result : length;
    }
    if (!strncmp(text, "ui service ", 11)) {
        int number;
        result = kstrtoint(text + 11, 10, &number);
        if (result)
            return result;
        mutex_lock(&cm_ui_lock);
        result = cm_ui_register(number);
        mutex_unlock(&cm_ui_lock);
        return result ? result : length;
    }
    if (!strcmp(text, "restore") || !strcmp(text, "reset")) {
        mutex_lock(&cm_shadow_control);
        result = cm_shadow_change(1, 1);
        mutex_unlock(&cm_shadow_control);
        return result ? result : length;
    }
    if (!strcmp(text, "wallclock on") || !strcmp(text, "wallclock off")) {
        mutex_lock(&cm_shadow_control);
        result = cm_wallclock_change(!strcmp(text, "wallclock on"), false);
        mutex_unlock(&cm_shadow_control);
        return result ? result : length;
    }
    if (!strcmp(text, "wallclock reset")) {
        mutex_lock(&cm_shadow_control);
        result = cm_wallclock_change(false, true);
        mutex_unlock(&cm_shadow_control);
        return result ? result : length;
    }
    if (!strcmp(text, "refresh on") || !strcmp(text, "refresh off")) {
        bool enabled = !strcmp(text, "refresh on");

        mutex_lock(&cm_shadow_control);
        result = 0;
        if (enabled && (!cm_display_sf || !cm_display_hwc))
            result = -ESRCH;
        else {
            WRITE_ONCE(cm_refresh_enabled, enabled);
            cm_device_retime();
        }
        mutex_unlock(&cm_shadow_control);
        return result ? result : length;
    }
    if (!strcmp(text, "audio on") || !strcmp(text, "audio off")) {
        mutex_lock(&cm_shadow_control);
        result = 0;
        if (!strcmp(text, "audio on") && !READ_ONCE(cm_audio_attached))
            result = -EAGAIN;
        else {
            WRITE_ONCE(cm_audio_enabled, !strcmp(text, "audio on"));
            cm_device_retime();
        }
        mutex_unlock(&cm_shadow_control);
        return result ? result : length;
    }
    if (!strncmp(text, "audio service ", 14) || !strncmp(text, "audio backend ", 14)) {
        int pid;

        result = kstrtoint(text + 14, 10, &pid);
        if (result)
            return result;
        mutex_lock(&cm_shadow_control);
        result = cm_audio_register(pid, !strncmp(text, "audio backend ", 14));
        cm_device_retime();
        mutex_unlock(&cm_shadow_control);
        return result ? result : length;
    }
    if (sscanf(text, "rate %31s %31s %c", numerator_text, denominator_text, &extra) != 2)
        return -EINVAL;
    result = kstrtoll(numerator_text, 10, &numerator);
    if (!result)
        result = kstrtoull(denominator_text, 10, &denominator);
    if (result)
        return result;
    if (numerator < 0 || !denominator)
        return -EINVAL;
    if (!READ_ONCE(cm_coarse_valid))
        return -EAGAIN;
    if (!cm_rate_is_one(numerator, denominator) && (!READ_ONCE(cm_timerfd_fops) ||
                                    !READ_ONCE(cm_timerfd_layout_valid)))
        return -EAGAIN;
    mutex_lock(&cm_shadow_control);
    result = cm_shadow_change(numerator, denominator);
    mutex_unlock(&cm_shadow_control);
    return result ? result : length;
}

static ssize_t madeinheaven_shadow_write(struct file *file, const char __user *buffer,
                                         size_t length, loff_t *position)
{
    char command[96];
    if (!length || length >= sizeof(command))
        return -EINVAL;
    if (copy_from_user(command, buffer, length))
        return -EFAULT;
    command[length] = 0;
    return cm_shadow_execute(command, length);
}

static long madeinheaven_control_ioctl(struct file *file, unsigned int command,
                                       unsigned long argument)
{
    if (command == CM_UI_THREAD || command == CM_UI_COMMAND || command == CM_UI_REPORT)
        return cm_ui_ioctl(command, argument);
    return madeinheaven_audio_ioctl(file, command, argument);
}

#endif
