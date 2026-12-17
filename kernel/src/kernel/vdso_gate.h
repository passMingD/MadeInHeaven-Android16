/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MADEINHEAVEN_VDSO_GATE_H
#define MADEINHEAVEN_VDSO_GATE_H
#ifndef MIH_GATE_NATIVE_OFFSET
#error "A vDSO profile generated from the target kernel is required"
#endif


#include <linux/cpu.h>
#include <linux/elf.h>

struct cm_vdso_patch {
    u32 *address;
    u32 original;
    u32 replacement;
};

/* Three clock gates: one AArch64 and two AArch32 (time/time64). */
static struct cm_vdso_patch cm_vdso_patches[3];
static unsigned long cm_lookup_address;
static unsigned long cm_patch_text_address;
static bool cm_vdso_gate_active;

/* Only these two exact, built-in kernel APIs lack module exports. Resolve their
 * real entry addresses; local CFI jump-table addresses are not interchangeable. */
static unsigned long __nocfi cm_lookup(const char *name)
{
    unsigned long (*lookup)(const char *) = (void *)cm_lookup_address;

    return lookup(name);
}
NOKPROBE_SYMBOL(cm_lookup);

static int __nocfi cm_vdso_patch_call(void **addresses, u32 *instructions, int count)
{
    int (*patch)(void **, u32 *, int) = (void *)cm_patch_text_address;

    return patch(addresses, instructions, count);
}
NOKPROBE_SYMBOL(cm_vdso_patch_call);

static int cm_vdso_gate_apply(bool enable)
{
    void *addresses[ARRAY_SIZE(cm_vdso_patches)];
    u32 instructions[ARRAY_SIZE(cm_vdso_patches)];
    unsigned int i;
    int result;

    for (i = 0; i < ARRAY_SIZE(cm_vdso_patches); i++) {
        addresses[i] = cm_vdso_patches[i].address;
        instructions[i] = enable ? cm_vdso_patches[i].replacement : cm_vdso_patches[i].original;
    }
    cpus_read_lock();
    result = cm_vdso_patch_call(addresses, instructions, ARRAY_SIZE(instructions));
    cpus_read_unlock();
    if (result)
        return result;
    for (i = 0; i < ARRAY_SIZE(cm_vdso_patches); i++)
        if (READ_ONCE(*cm_vdso_patches[i].address) != instructions[i])
            return -EIO;
    cm_vdso_gate_active = enable;
    return 0;
}

static void cm_vdso_gate_stop(void)
{
    int result;

    if (!cm_vdso_gate_active)
        return;
    result = cm_vdso_gate_apply(false);
    if (result)
        pr_err("madeinheaven: vDSO gate restore failed: %d\n", result);
}

static int cm_vdso_gate_start(void)
{
    struct kprobe lookup = { .symbol_name = "kallsyms_lookup_name" };
    unsigned long native, compat;
    int result = register_kprobe(&lookup);
    unsigned int i;

    if (result)
        return result;
    cm_lookup_address = (unsigned long)lookup.addr;
    unregister_kprobe(&lookup);
    native = cm_lookup("vdso_start");
    compat = cm_lookup("vdso32_start");
    cm_patch_text_address = cm_lookup("aarch64_insn_patch_text");
    if (!native || !compat || !cm_patch_text_address ||
        cm_lookup("vdso_end") - native != MIH_GATE_NATIVE_IMAGE_SIZE ||
        cm_lookup("vdso32_end") - compat != MIH_GATE_COMPAT_IMAGE_SIZE ||
        memcmp((void *)native, ELFMAG, SELFMAG) ||
        memcmp((void *)compat, ELFMAG, SELFMAG) ||
        ((Elf64_Ehdr *)native)->e_machine != EM_AARCH64 ||
        ((Elf32_Ehdr *)compat)->e_machine != EM_ARM)
        return -ELIBBAD;
    /* 6.12-to-6.12.81 Android16 vDSO disassembly verified byte-for-byte against
     * this device's vdso64/vdso32 images. Make the existing coarse test set Z=1;
     * its existing BEQ/BEQ.N then selects the syscall fallback. */
    cm_vdso_patches[0] = (struct cm_vdso_patch) {
        .address = (u32 *)(native + MIH_GATE_NATIVE_OFFSET),
        .original = 0xf27b051f, .replacement = 0xeb08011f,
    };
    cm_vdso_patches[1] = (struct cm_vdso_patch) {
        .address = (u32 *)(compat + MIH_GATE_COMPAT_TIME_OFFSET),
        .original = 0x0f60f010, .replacement = 0x0f00ebb0,
    };
    cm_vdso_patches[2] = (struct cm_vdso_patch) {
        .address = (u32 *)(compat + MIH_GATE_COMPAT_TIME64_OFFSET),
        .original = 0x0f60f010, .replacement = 0x0f00ebb0,
    };
    for (i = 0; i < ARRAY_SIZE(cm_vdso_patches); i++)
        if (READ_ONCE(*cm_vdso_patches[i].address) != cm_vdso_patches[i].original)
            return -ESTALE;
    if (READ_ONCE(*(u32 *)(native + MIH_GATE_NATIVE_OFFSET + 4)) != 0x540002c0 ||
        READ_ONCE(*(u16 *)(compat + MIH_GATE_COMPAT_TIME_OFFSET + 4)) != 0xd01c ||
        READ_ONCE(*(u16 *)(compat + MIH_GATE_COMPAT_TIME64_OFFSET + 4)) != 0xd023)
        return -ESTALE;
    result = cm_vdso_gate_apply(true);
    if (result) {
        /* A failed multi-address write may have partially applied. All three
         * original instructions were checked before the first write. */
        int restore = cm_vdso_gate_apply(false);

        pr_err("madeinheaven: vDSO gate failed=%d rollback=%d\n", result, restore);
    }
    return result;
}

#endif
