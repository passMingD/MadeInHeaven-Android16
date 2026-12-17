/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MADEINHEAVEN_AUDIO_SERVICE_COMPAT_H
#define MADEINHEAVEN_AUDIO_SERVICE_COMPAT_H
#include "audio_wire.h"

static bool cm_audio_enabled = true;
static bool cm_audio_attached;
static struct pid *cm_audio_service;
static struct pid *cm_audio_backends[16];
static struct cm_audio_wire cm_audio_report;
static DEFINE_SPINLOCK(cm_audio_report_lock);

static bool cm_audio_physical_pid(const struct pid *pid)
{
    unsigned int i;
    if (!READ_ONCE(cm_audio_enabled) || !pid)
        return false;
    for (i = 0; i < ARRAY_SIZE(cm_audio_backends); i++)
        if (pid == READ_ONCE(cm_audio_backends[i]))
            return true;
    return false;
}

static void cm_audio_stop(void)
{
    unsigned int i;
    WRITE_ONCE(cm_audio_enabled, false);
    put_pid(cm_audio_service);
    cm_audio_service = NULL;
    for (i = 0; i < ARRAY_SIZE(cm_audio_backends); i++) {
        put_pid(cm_audio_backends[i]);
        cm_audio_backends[i] = NULL;
    }
}

static int cm_audio_start(void)
{
    return 0;
}

/* Called with cm_shadow_control held. The command node remains root writable. */
static int cm_audio_register(pid_t number, bool backend)
{
    struct pid *pid = NULL;
    struct task_struct *task;
    unsigned int i;
    char name[TASK_COMM_LEN];
    if (number < 0)
        return -EINVAL;
    if (number) {
        pid = find_get_pid(number);
        if (!pid)
            return -ESRCH;
        task = get_pid_task(pid, PIDTYPE_TGID);
        if (!task) {
            put_pid(pid);
            return -ESRCH;
        }
        get_task_comm(name, task);
        put_task_struct(task);
        if (!backend && strcmp(name, "audioserver")) {
            put_pid(pid);
            return -EINVAL;
        }
    }
    if (!backend) {
        WRITE_ONCE(cm_audio_enabled, number != 0);
        WRITE_ONCE(cm_audio_attached, false);
        put_pid(cm_audio_service);
        cm_audio_service = pid;
        return 0;
    }
    for (i = 0; i < ARRAY_SIZE(cm_audio_backends); i++) {
        if (!number) {
            struct pid *old = cm_audio_backends[i];
            WRITE_ONCE(cm_audio_backends[i], NULL);
            put_pid(old);
        } else if (cm_audio_backends[i] == pid) {
            put_pid(pid);
            return 0;
        }
    }
    if (!number)
        return 0;
    for (i = 0; i < ARRAY_SIZE(cm_audio_backends); i++)
        if (!cm_audio_backends[i]) {
            WRITE_ONCE(cm_audio_backends[i], pid);
            return 0;
        }
    put_pid(pid);
    return -ENOSPC;
}

static long madeinheaven_audio_ioctl(struct file *file, unsigned int command,
                                     unsigned long argument)
{
    struct cm_audio_wire value = { .version = CM_AUDIO_ABI };
    struct cm_shadow_state state;
    unsigned long flags;
    s64 offset;
    if (command == CM_AUDIO_GET) {
        state = cm_shadow_snapshot();
        value.physical_ns = ktime_get();
        if (!cm_shadow_offset(&state, value.physical_ns, &offset) ||
            check_add_overflow(value.physical_ns, offset, &value.virtual_ns))
            return -ERANGE;
        value.numerator = state.numerator;
        value.denominator = state.denominator;
        value.generation = state.generation;
        value.flags = (READ_ONCE(cm_audio_enabled) ? CM_AUDIO_ENABLED : 0) |
                      (READ_ONCE(cm_audio_attached) ? CM_AUDIO_ATTACHED : 0);
        return copy_to_user((void __user *)argument, &value, sizeof(value)) ? -EFAULT : 0;
    }
    if (command != CM_AUDIO_REPORT)
        return -ENOTTY;
    if (task_tgid(current) != READ_ONCE(cm_audio_service))
        return -EPERM;
    if (copy_from_user(&value, (void __user *)argument, sizeof(value)))
        return -EFAULT;
    if (value.version != CM_AUDIO_ABI)
        return -EPROTO;
    spin_lock_irqsave(&cm_audio_report_lock, flags);
    cm_audio_report = value;
    spin_unlock_irqrestore(&cm_audio_report_lock, flags);
    WRITE_ONCE(cm_audio_attached, !!(value.flags & CM_AUDIO_ATTACHED));
    return 0;
}

static int cm_audio_status(char *text, size_t length)
{
    struct cm_audio_wire value;
    unsigned long flags;
    unsigned int i, count = 0;
    spin_lock_irqsave(&cm_audio_report_lock, flags);
    value = cm_audio_report;
    spin_unlock_irqrestore(&cm_audio_report_lock, flags);
    for (i = 0; i < ARRAY_SIZE(cm_audio_backends); i++)
        count += !!READ_ONCE(cm_audio_backends[i]);
    return scnprintf(text, length,
        "audio_mode=service-sonic\naudio_enabled=%u\naudio_attached=%u\n"
        "audio_service_pid=%d\naudio_backends=%u\naudio_streams=%u\n"
        "audio_calls=%llu\naudio_logical_frames=%llu\naudio_physical_frames=%llu\n"
        "audio_errors=%llu\naudio_unsupported=%llu\n",
        READ_ONCE(cm_audio_enabled), READ_ONCE(cm_audio_attached),
        pid_nr(cm_audio_service), count, value.streams, value.calls,
        value.logical_frames, value.physical_frames, value.errors, value.unsupported);
}
#endif
