// SPDX-License-Identifier: GPL-2.0
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/uaccess.h>
#include <linux/timekeeping.h>

#include "vdso_shadow.h"

static ssize_t madeinheaven_read(struct file *file, char __user *buffer,
                                 size_t length, loff_t *position)
{
    return madeinheaven_shadow_read(file, buffer, length, position);
}

static const struct file_operations madeinheaven_operations = {
    .owner = THIS_MODULE,
    .read = madeinheaven_read,
    .write = madeinheaven_shadow_write,
    .unlocked_ioctl = madeinheaven_control_ioctl,
    .compat_ioctl = madeinheaven_control_ioctl,
    .llseek = noop_llseek,
};

static struct miscdevice madeinheaven_device = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "madeinheaven",
    .fops = &madeinheaven_operations,
    .mode = 0600,
};

static int __init madeinheaven_init(void)
{
    int result = madeinheaven_shadow_start();

    if (result)
        return result;
    result = misc_register(&madeinheaven_device);
    if (result)
        madeinheaven_shadow_stop();
    if (!result)
        pr_info("madeinheaven: diagnostic backend loaded\n");
    if (!result)
        cm_ui_start();
    return result;
}

static void __exit madeinheaven_exit(void)
{
    if (cm_shadow_registered) {
        int result = cm_native_handoff();

        if (result)
            pr_err("madeinheaven: unloading with incomplete native handoff: %d\n", result);
    }
    cm_ui_stop();
    misc_deregister(&madeinheaven_device);
    madeinheaven_shadow_stop();
    pr_info("madeinheaven: unloaded\n");
}

module_init(madeinheaven_init);
module_exit(madeinheaven_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("时间要开始加速喽！");
