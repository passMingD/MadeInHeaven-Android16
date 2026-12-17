/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MADEINHEAVEN_UI_LIFECYCLE_H
#define MADEINHEAVEN_UI_LIFECYCLE_H
#include <linux/kmod.h>

static char *ui_helper = "/dev/madeinheaven-ui-loader-104";
module_param(ui_helper, charp, 0400);
MODULE_PARM_DESC(ui_helper, "Framework UI injector; empty disables automatic injection");
static unsigned long cm_ui_umh_setup_address;
static unsigned long cm_ui_umh_exec_address;

static int __nocfi cm_ui_helper_wait(const char *operation, int wait)
{
    struct subprocess_info *(*setup)(const char *, char **, char **, gfp_t,
        int (*)(struct subprocess_info *, struct cred *),
        void (*)(struct subprocess_info *), void *) = (void *)cm_ui_umh_setup_address;
    int (*execute)(struct subprocess_info *, int) = (void *)cm_ui_umh_exec_address;
    struct subprocess_info *info;
    char *arguments[] = { ui_helper, (char *)operation, NULL };
    char *environment[] = { "PATH=/system/bin:/system/xbin", "HOME=/", NULL };
    if (!ui_helper || !*ui_helper || !setup || !execute)
        return -ENOENT;
    info = setup(ui_helper, arguments, environment, GFP_KERNEL, NULL, NULL, NULL);
    if (!info)
        return -ENOMEM;
    /* Android may replace every helper path with an empty static path. */
    info->path = ui_helper;
    return execute(info, wait);
}

static int cm_ui_helper(const char *operation)
{
    return cm_ui_helper_wait(operation, UMH_WAIT_PROC);
}

static atomic_t cm_ui_unload_requested = ATOMIC_INIT(0);
static void cm_ui_cancel_unload(void)
{
    atomic_set(&cm_ui_unload_requested, 0);
}
static void cm_ui_unload_work(struct work_struct *work)
{
    /* Wait only for exec: waiting for delete_module to finish deadlocks exit. */
    int result = cm_ui_helper_wait("unload", UMH_WAIT_EXEC);

    if (result) {
        WRITE_ONCE(cm_ui_helper_result, result);
        atomic_set(&cm_ui_unload_requested, 0);
        pr_err("madeinheaven: unload helper exec failed: %d\n", result);
    }
}
static DECLARE_WORK(cm_ui_unloader, cm_ui_unload_work);

static int cm_ui_request_unload(void)
{
    if (!ui_helper || !*ui_helper || !cm_ui_umh_exec_address)
        return -ENOENT;
    if (atomic_cmpxchg(&cm_ui_unload_requested, 0, 1))
        return -EALREADY;
    schedule_work(&cm_ui_unloader);
    return 0;
}

static void cm_ui_load_work(struct work_struct *work)
{
    int result = cm_ui_helper("start");
    WRITE_ONCE(cm_ui_helper_result, result);
    pr_info("madeinheaven: framework UI helper result=%d\n", result);
}
static DECLARE_WORK(cm_ui_work, cm_ui_load_work);

static void cm_ui_start(void)
{
    if (ui_helper && *ui_helper)
    {
        cm_ui_umh_setup_address = cm_lookup("call_usermodehelper_setup");
        cm_ui_umh_exec_address = cm_lookup("call_usermodehelper_exec");
        schedule_work(&cm_ui_work);
    }
}

static void cm_ui_stop(void)
{
    cancel_work_sync(&cm_ui_work);
    cancel_work_sync(&cm_ui_unloader);
    if (!atomic_read(&cm_ui_unload_requested) && !READ_ONCE(cm_ui_helper_result)) {
        int result = cm_ui_helper("stop");
        pr_info("madeinheaven: framework UI removal result=%d\n", result);
    }
}
#endif
