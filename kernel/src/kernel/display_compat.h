/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MADEINHEAVEN_DISPLAY_COMPAT_H
#define MADEINHEAVEN_DISPLAY_COMPAT_H

#include <linux/file.h>
#include <linux/net.h>
#include <linux/pid.h>
#include <linux/sched/signal.h>
#include <net/sock.h>
#include <uapi/linux/sync_file.h>

static bool cm_refresh_enabled = true;
static struct pid *cm_display_sf, *cm_display_hwc;
static bool cm_audio_physical_pid(const struct pid *pid);
static atomic64_t cm_display_native_calls = ATOMIC64_INIT(0);
static atomic64_t cm_display_events = ATOMIC64_INIT(0);
static atomic64_t cm_display_fences = ATOMIC64_INIT(0);
static atomic64_t cm_display_rejected = ATOMIC64_INIT(0);

static bool cm_display_physical_pid(const struct pid *pid)
{
    return READ_ONCE(cm_refresh_enabled) && pid &&
           (pid == cm_display_sf || pid == cm_display_hwc);
}

static struct cm_shadow_state cm_current_shadow_state(void)
{
    struct cm_shadow_state state = cm_shadow_snapshot();

    if (cm_ui_physical_current() || cm_display_physical_pid(task_tgid(current)) ||
        cm_audio_physical_pid(task_tgid(current))) {
        state = cm_physical_state(state);
        atomic64_inc(&cm_display_native_calls);
    }
    return state;
}

/* Android 15 DisplayEventReceiver::Event; identical aligned layout on ARM32/64.
 * The device's traced BitTube packets are 216 bytes. IDs/counts stay unmodified. */
struct cm_display_event {
    u32 type, pad;
    u64 display_id;
    s64 timestamp;
    union {
        struct {
            u32 count, pad;
            s64 interval;
            u32 preferred, length;
            struct {
                s64 id, deadline, presentation;
            } timeline[7];
        } vsync;
        struct { u32 id, pad; s64 period; } mode;
    } data;
};

#define CM_DISPLAY_VSYNC 0x7673796eU
#define CM_DISPLAY_MODE 0x6d6f6465U

static bool cm_display_timestamp(struct cm_shadow_state state, s64 *value)
{
    s64 offset;

    if (*value <= 0)
        return true;
    return cm_shadow_offset_at(state, *value, &offset) &&
           !check_add_overflow(*value, offset, value);
}

struct cm_display_recv_call {
    void __user *buffer;
    size_t length;
};

static int cm_display_recv_enter(struct kretprobe_instance *instance,
                                 struct pt_regs *regs)
{
    struct cm_display_recv_call *call = (void *)instance->data;
    struct file *file;
    struct socket *socket;
    bool match = false;

    if (cm_ui_physical_current() || !READ_ONCE(cm_refresh_enabled) ||
        cm_display_physical_pid(task_tgid(current)) ||
        !cm_shadow_snapshot().active)
        return 1;
    file = fget(regs->regs[0]);
    if (!file)
        return 1;
    socket = sock_from_file(file);
    /* BitTube's socketpair retains SurfaceFlinger's peer identity after Binder
     * transfers its receiving fd to an application. Ignore other sockets. */
    if (socket && socket->type == SOCK_SEQPACKET && socket->sk &&
        socket->sk->sk_family == AF_UNIX &&
        READ_ONCE(socket->sk->sk_peer_pid) == cm_display_sf)
        match = true;
    fput(file);
    if (!match)
        return 1;
    call->buffer = (void __user *)regs->regs[1];
    call->length = regs->regs[2];
    return 0;
}
NOKPROBE_SYMBOL(cm_display_recv_enter);

static int cm_display_recv_return(struct kretprobe_instance *instance,
                                  struct pt_regs *regs)
{
    struct cm_display_recv_call *call = (void *)instance->data;
    struct cm_shadow_state state = cm_shadow_snapshot(), segment;
    struct cm_display_event event;
    long length = regs->regs[0];
    size_t at;
    unsigned int i;
    void __user *output;

    if (length <= 0 || !state.active || !READ_ONCE(cm_refresh_enabled) ||
        length > call->length || length % sizeof(event))
        return 0;
    pagefault_disable();
    for (at = 0; at < length; at += sizeof(event)) {
        output = (char __user *)call->buffer + at;
        if (__copy_from_user_inatomic(&event, output, sizeof(event)))
            goto rejected;
        if (event.type != CM_DISPLAY_VSYNC && event.type != CM_DISPLAY_MODE)
            continue;
        segment = cm_shadow_at(state, event.timestamp);
        if (!cm_display_timestamp(state, &event.timestamp))
            goto rejected;
        if (event.type == CM_DISPLAY_VSYNC) {
            if (!event.data.vsync.length || event.data.vsync.length > 7 ||
                event.data.vsync.preferred >= event.data.vsync.length ||
                !cm_forward_delta(event.data.vsync.interval, segment.numerator,
                                   segment.denominator, &event.data.vsync.interval))
                goto rejected;
            for (i = 0; i < event.data.vsync.length; i++) {
                if (!cm_display_timestamp(state, &event.data.vsync.timeline[i].deadline) ||
                    !cm_display_timestamp(state, &event.data.vsync.timeline[i].presentation))
                    goto rejected;
            }
        } else if (!cm_forward_delta(event.data.mode.period, segment.numerator,
                                      segment.denominator, &event.data.mode.period)) {
            goto rejected;
        }
        if (__copy_to_user_inatomic(output, &event, sizeof(event)))
            goto rejected;
        atomic64_inc(&cm_display_events);
    }
    pagefault_enable();
    return 0;
rejected:
    pagefault_enable();
    atomic64_inc(&cm_display_rejected);
    return 0;
}
NOKPROBE_SYMBOL(cm_display_recv_return);

struct cm_display_fence_call {
    void __user *info;
    u32 capacity;
};

static int cm_display_fence_enter(struct kretprobe_instance *instance,
                                  struct pt_regs *regs)
{
    struct cm_display_fence_call *call = (void *)instance->data;
    struct sync_file_info info;
    unsigned long missing;

    if (cm_ui_physical_current() || !READ_ONCE(cm_refresh_enabled) ||
        cm_display_physical_pid(task_tgid(current)) ||
        !cm_shadow_snapshot().active || regs->regs[1] != SYNC_IOC_FILE_INFO)
        return 1;
    call->info = (void __user *)regs->regs[2];
    pagefault_disable();
    missing = __copy_from_user_inatomic(&info, call->info, sizeof(info));
    pagefault_enable();
    if (missing)
        return 1;
    call->capacity = info.num_fences;
    return !call->capacity;
}
NOKPROBE_SYMBOL(cm_display_fence_enter);

static int cm_display_fence_return(struct kretprobe_instance *instance,
                                   struct pt_regs *regs)
{
    struct cm_display_fence_call *call = (void *)instance->data;
    struct cm_shadow_state state = cm_shadow_snapshot();
    struct sync_file_info info;
    struct sync_fence_info fence;
    struct sync_fence_info __user *output;
    s64 timestamp;
    u32 i;

    if ((long)regs->regs[0] || !state.active || !READ_ONCE(cm_refresh_enabled))
        return 0;
    pagefault_disable();
    if (__copy_from_user_inatomic(&info, call->info, sizeof(info)) ||
        info.num_fences > call->capacity)
        goto rejected;
    output = u64_to_user_ptr(info.sync_fence_info);
    for (i = 0; i < info.num_fences; i++) {
        if (__copy_from_user_inatomic(&fence, output + i, sizeof(fence)))
            goto rejected;
        if (!fence.timestamp_ns)
            continue;
        timestamp = fence.timestamp_ns;
        if (!cm_display_timestamp(state, &timestamp))
            goto rejected;
        if (__copy_to_user_inatomic(&output[i].timestamp_ns, &timestamp, sizeof(timestamp)))
            goto rejected;
        atomic64_inc(&cm_display_fences);
    }
    pagefault_enable();
    return 0;
rejected:
    pagefault_enable();
    atomic64_inc(&cm_display_rejected);
    return 0;
}
NOKPROBE_SYMBOL(cm_display_fence_return);

static struct kretprobe cm_display_probes[] = {
    { .kp = { .symbol_name = "__sys_recvfrom" },
      .entry_handler = cm_display_recv_enter, .handler = cm_display_recv_return,
      .maxactive = 128, .data_size = sizeof(struct cm_display_recv_call) },
    { .kp = { .symbol_name = "sync_file_ioctl" },
      .entry_handler = cm_display_fence_enter, .handler = cm_display_fence_return,
      .maxactive = 128, .data_size = sizeof(struct cm_display_fence_call) },
};
static unsigned int cm_display_probe_count;

static void cm_display_stop(void)
{
    while (cm_display_probe_count)
        unregister_kretprobe(&cm_display_probes[--cm_display_probe_count]);
}

static void cm_display_release(void)
{
    put_pid(cm_display_sf);
    put_pid(cm_display_hwc);
    cm_display_sf = cm_display_hwc = NULL;
}

static int cm_display_start(void)
{
    struct task_struct *task;
    char name[TASK_COMM_LEN];
    int result;

    BUILD_BUG_ON(sizeof(struct cm_display_event) != 216);
    rcu_read_lock();
    for_each_process(task) {
        get_task_comm(name, task);
        if (!cm_display_sf && !strcmp(name, "surfaceflinger"))
            cm_display_sf = get_pid(task_tgid(task));
        if (!cm_display_hwc &&
            (!strcmp(name, "composer@2.3-se") ||
             !strncmp(name, "vendor.qti.hard", TASK_COMM_LEN - 1)))
            cm_display_hwc = get_pid(task_tgid(task));
    }
    rcu_read_unlock();
    while (cm_display_probe_count < ARRAY_SIZE(cm_display_probes)) {
        result = register_kretprobe(&cm_display_probes[cm_display_probe_count]);
        if (result) {
            cm_display_stop();
            return result;
        }
        cm_display_probe_count++;
    }
    return 0;
}

static int cm_display_status(char *buffer, size_t size)
{
    unsigned int i;
    unsigned long missed = 0;

    for (i = 0; i < cm_display_probe_count; i++)
        missed += READ_ONCE(cm_display_probes[i].nmissed) +
                  READ_ONCE(cm_display_probes[i].kp.nmissed);
    return scnprintf(buffer, size,
                     "refresh_compensation=%u\ndisplay_backend=physical-compositor-mapped-vsync\n"
                     "display_surfaceflinger_pid=%d\ndisplay_hwc_pid=%d\n"
                     "display_native_calls=%lld\ndisplay_events_mapped=%lld\n"
                     "display_fences_mapped=%lld\ndisplay_rejected=%lld\ndisplay_missed=%lu\n",
                     READ_ONCE(cm_refresh_enabled), pid_nr(cm_display_sf), pid_nr(cm_display_hwc),
                     atomic64_read(&cm_display_native_calls), atomic64_read(&cm_display_events),
                     atomic64_read(&cm_display_fences), atomic64_read(&cm_display_rejected), missed);
}

#endif
