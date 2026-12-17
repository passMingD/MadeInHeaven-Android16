/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MADEINHEAVEN_UI_BRIDGE_H
#define MADEINHEAVEN_UI_BRIDGE_H
#include <linux/pid.h>
#include <linux/sched/signal.h>
#include "ui_wire.h"

static struct pid *cm_ui_process;
static struct pid *cm_ui_threads[8];
static DEFINE_MUTEX(cm_ui_lock);
static struct cm_ui_report cm_ui_report;
static int cm_ui_helper_result = -EAGAIN;
static ssize_t cm_shadow_execute(char *command, size_t length);

static bool cm_ui_physical_current(void)
{
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(cm_ui_threads); i++)
        if (task_pid(current) == READ_ONCE(cm_ui_threads[i]))
            return true;
    return false;
}

static int cm_ui_register(int number)
{
    struct pid *pid = find_get_pid(number);
    struct task_struct *task;
    char name[TASK_COMM_LEN];

    if (!pid)
        return -ESRCH;
    task = get_pid_task(pid, PIDTYPE_TGID);
    if (!task) {
        put_pid(pid);
        return -ESRCH;
    }
    get_task_comm(name, task);
    put_task_struct(task);
    if (strcmp(name, "system_server") ||
        (cm_ui_process && cm_ui_process != pid)) {
        put_pid(pid);
        return -EPERM;
    }
    if (cm_ui_process)
        put_pid(pid);
    else
        WRITE_ONCE(cm_ui_process, pid);
    return 0;
}

static long cm_ui_ioctl(unsigned int command, unsigned long argument)
{
    struct cm_ui_command value;
    struct cm_ui_report report;
    unsigned int i;
    int result = -ENOSPC;

    if (task_tgid(current) != READ_ONCE(cm_ui_process))
        return -EPERM;
    if (command == CM_UI_THREAD) {
        mutex_lock(&cm_ui_lock);
        for (i = 0; i < ARRAY_SIZE(cm_ui_threads); i++) {
            if (cm_ui_threads[i] == task_pid(current)) {
                result = 0;
                break;
            }
            if (!cm_ui_threads[i]) {
                WRITE_ONCE(cm_ui_threads[i], get_pid(task_pid(current)));
                result = 0;
                break;
            }
        }
        mutex_unlock(&cm_ui_lock);
        return result;
    }
    if (command == CM_UI_COMMAND) {
        if (copy_from_user(&value, (void __user *)argument, sizeof(value)))
            return -EFAULT;
        value.text[sizeof(value.text) - 1] = 0;
        /* The UI cannot change its authorized process or the audio owner. */
        if (!strncmp(value.text, "ui ", 3) || !strncmp(value.text, "audio service ", 14) ||
            !strncmp(value.text, "audio backend ", 14))
            return -EPERM;
        result = cm_shadow_execute(value.text, strlen(value.text));
        return result < 0 ? result : 0;
    }
    if (command != CM_UI_REPORT)
        return -ENOTTY;
    if (copy_from_user(&report, (void __user *)argument, sizeof(report)))
        return -EFAULT;
    report.detail[sizeof(report.detail) - 1] = 0;
    mutex_lock(&cm_ui_lock);
    cm_ui_report = report;
    mutex_unlock(&cm_ui_lock);
    return 0;
}

static int cm_ui_status(char *text, size_t size)
{
    int result;
    mutex_lock(&cm_ui_lock);
    result = scnprintf(text, size,
        "ui_pid=%d\nui_state=%d\nui_layer=%d\nui_helper_result=%d\nui_detail=%s\n",
        pid_nr(cm_ui_process), cm_ui_report.state, cm_ui_report.layer,
        READ_ONCE(cm_ui_helper_result), cm_ui_report.detail);
    mutex_unlock(&cm_ui_lock);
    return result;
}

/* Probes must have stopped before releasing the thread identities. */
static void cm_ui_release(void)
{
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(cm_ui_threads); i++) {
        put_pid(cm_ui_threads[i]);
        cm_ui_threads[i] = NULL;
    }
    put_pid(cm_ui_process);
    cm_ui_process = NULL;
}
#endif
