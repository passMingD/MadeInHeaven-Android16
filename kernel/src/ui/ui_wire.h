/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MADEINHEAVEN_UI_WIRE_H
#define MADEINHEAVEN_UI_WIRE_H
#include <linux/ioctl.h>
#include <linux/types.h>

struct cm_ui_command { char text[96]; };
struct cm_ui_report { __s32 state, layer; char detail[160]; };
#define CM_UI_THREAD _IO('C', 0x60)
#define CM_UI_COMMAND _IOW('C', 0x61, struct cm_ui_command)
#define CM_UI_REPORT _IOW('C', 0x62, struct cm_ui_report)
#endif
