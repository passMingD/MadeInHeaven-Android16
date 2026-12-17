/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MADEINHEAVEN_IPC_COMPAT_H
#define MADEINHEAVEN_IPC_COMPAT_H

#include <net/af_unix.h>

static atomic64_t cm_property_sends = ATOMIC64_INIT(0);
static atomic64_t cm_property_epipe = ATOMIC64_INIT(0);
static bool cm_property_registered;

static bool cm_property_peer(struct sock *sk)
{
    static const char regular[] = "/dev/socket/property_service";
    static const char system[] = "/dev/socket/property_service_for_system";
    struct sock *peer;
    struct unix_address *address;
    bool match = false;

    /* The connection owns its peer reference while this state lock is held. */
    unix_state_lock(sk);
    peer = unix_sk(sk)->peer;
    address = peer ? READ_ONCE(unix_sk(peer)->addr) : NULL;
    if (address && address->name->sun_family == AF_UNIX) {
        const char *path = address->name->sun_path;
        int available = address->len - offsetof(struct sockaddr_un, sun_path);

        match = (available >= (int)sizeof(regular) &&
                 !memcmp(path, regular, sizeof(regular))) ||
                (available >= (int)sizeof(system) &&
                 !memcmp(path, system, sizeof(system)));
    }
    unix_state_unlock(sk);
    return match;
}
NOKPROBE_SYMBOL(cm_property_peer);

static int cm_property_enter(struct kretprobe_instance *instance, struct pt_regs *regs)
{
    struct socket *socket = (void *)regs->regs[0];
    struct msghdr *message = (void *)regs->regs[1];

    if (!READ_ONCE(cm_shadow_state.active) || !socket || !socket->sk ||
        !message || (message->msg_flags & MSG_NOSIGNAL) ||
        !cm_property_peer(socket->sk))
        return 1;
    /* A mapped receive timeout may close the peer before bionic's writev.
     * Keep the real error return so property_set reports the failed request. */
    message->msg_flags |= MSG_NOSIGNAL;
    atomic64_inc(&cm_property_sends);
    return 0;
}
NOKPROBE_SYMBOL(cm_property_enter);

static int cm_property_return(struct kretprobe_instance *instance, struct pt_regs *regs)
{
    if ((long)regs->regs[0] == -EPIPE) {
        s64 count = atomic64_inc_return(&cm_property_epipe);

        if (count <= 16)
            pr_warn("madeinheaven: property send EPIPE pid=%d comm=%s count=%lld\n",
                    task_pid_nr(current), current->comm, count);
    }
    return 0;
}
NOKPROBE_SYMBOL(cm_property_return);

static struct kretprobe cm_property_probe = {
    .kp = { .symbol_name = "unix_stream_sendmsg" },
    .entry_handler = cm_property_enter,
    .handler = cm_property_return,
    .maxactive = 1024,
};

static int cm_ipc_start(void)
{
    int result = register_kretprobe(&cm_property_probe);

    cm_property_registered = !result;
    return result;
}

static void cm_ipc_stop(void)
{
    if (cm_property_registered) {
        unregister_kretprobe(&cm_property_probe);
        cm_property_registered = false;
    }
}

static int cm_ipc_status(char *buffer, size_t size)
{
    return scnprintf(buffer, size,
                     "property_sigpipe_guard=%u\nproperty_sends=%lld\nproperty_epipe=%lld\n"
                     "property_probe_missed=%lu\n",
                     cm_property_registered, atomic64_read(&cm_property_sends),
                     atomic64_read(&cm_property_epipe),
                     READ_ONCE(cm_property_probe.nmissed) +
                     READ_ONCE(cm_property_probe.kp.nmissed));
}

#endif
