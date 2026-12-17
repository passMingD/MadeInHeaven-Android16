/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MADEINHEAVEN_AUDIO_WIRE_H
#define MADEINHEAVEN_AUDIO_WIRE_H
#include <linux/types.h>
#include <linux/ioctl.h>
#define CM_AUDIO_ABI 1
#define CM_AUDIO_ENABLED 1U
#define CM_AUDIO_ATTACHED 2U
struct cm_audio_wire {
    __u32 version, flags;
    __s64 numerator;
    __u64 denominator, generation;
    __s64 physical_ns, virtual_ns;
    __u64 calls, logical_frames, physical_frames, errors, unsupported;
    __u32 streams, reserved;
};
#define CM_AUDIO_GET _IOR('C', 0x50, struct cm_audio_wire)
#define CM_AUDIO_REPORT _IOW('C', 0x51, struct cm_audio_wire)
#endif
