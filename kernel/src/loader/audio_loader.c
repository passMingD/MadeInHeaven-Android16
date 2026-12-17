/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include "audio_elf.h"
#include <dlfcn.h>
#include <signal.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/wait.h>

struct cm_regs {
    uint64_t x[31], sp, pc, pstate;
};
static bool cm_stopped;

static uint64_t cm_physical_ns(void)
{
    uint64_t ticks, frequency;
    __asm__ volatile("isb; mrs %0, cntvct_el0; mrs %1, cntfrq_el0"
                     : "=r"(ticks), "=r"(frequency));
    return (unsigned __int128)ticks * 1000000000 / frequency;
}

static int cm_wait(pid_t pid, int *status)
{
    uint64_t until = cm_physical_ns() + 8000000000ULL;
    do {
        pid_t result = waitpid(pid, status, __WALL | WNOHANG);
        if (result == pid) {
            cm_stopped = WIFSTOPPED(*status);
            return 0;
        }
        if (result < 0)
            return -1;
        usleep(500);
    } while (cm_physical_ns() < until);
    errno = ETIMEDOUT;
    return -1;
}

static int cm_regs_get(pid_t pid, struct cm_regs *regs)
{
    struct iovec iov = { regs, sizeof(*regs) };
    return ptrace(PTRACE_GETREGSET, pid, (void *)NT_PRSTATUS, &iov);
}

static int cm_regs_set(pid_t pid, struct cm_regs *regs)
{
    struct iovec iov = { regs, sizeof(*regs) };
    return ptrace(PTRACE_SETREGSET, pid, (void *)NT_PRSTATUS, &iov);
}

static int cm_memory(int fd, uintptr_t address, void *data, size_t size, bool write)
{
    ssize_t result = write ? pwrite(fd, data, size, address) :
                             pread(fd, data, size, address);
    return result == (ssize_t)size ? 0 : -1;
}

static int cm_call(pid_t pid, const struct cm_regs *saved, uintptr_t stack,
                   uintptr_t function, const uint64_t *args, size_t count,
                   uint64_t *result)
{
    struct cm_regs call = *saved;
    int status;
    size_t i;

    if (!function || count > 8 || !cm_stopped)
        return -1;
    for (i = 0; i < count; i++)
        call.x[i] = args[i];
    call.pc = function;
    call.sp = stack ? stack : saved->sp;
    call.x[30] = 0;
    if (cm_regs_set(pid, &call) || ptrace(PTRACE_CONT, pid, NULL, NULL))
        return -1;
    cm_stopped = false;
    if (cm_wait(pid, &status)) {
        perror("wait for remote return");
        return -1;
    }
    if (!WIFSTOPPED(status) || cm_regs_get(pid, &call))
        return -1;
    if (WSTOPSIG(status) != SIGSEGV || call.pc) {
        fprintf(stderr, "remote call stopped signal=%d pc=0x%llx fn=0x%lx\n",
                WSTOPSIG(status), (unsigned long long)call.pc, (unsigned long)function);
        errno = EPROTO;
        return -1;
    }
    *result = call.x[0];
    return 0;
}

int main(int argc, char **argv)
{
    uintptr_t mmap_fn, munmap_fn, dlopen_fn, dlsym_fn, dlerror_fn;
    struct cm_regs saved;
    unsigned char fpsimd[1024];
    struct iovec fp = { fpsimd, sizeof(fpsimd) };
    uint64_t args[8], memory = 0, handle, function, result;
    char mem_path[64], text[2048];
    pid_t pid;
    int fd = -1, status, exit_code = 1;
    bool attached = false, have_regs = false, have_fp = false;
    const char *entry;
#ifndef MADEINHEAVEN_UI_LOADER
    uintptr_t node_address = 0, installed_address = 0, close_fn = 0;
    size_t node_size = 0, installed_size = 0;
    int node_value = -1;
    unsigned char installed = 1;
    bool release = argc == 4 && !strcmp(argv[3], "release");
#endif

    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc != 4) {
        fprintf(stderr, "usage: %s TARGET_PID /absolute/library.so probe|install|status|stop|release\n", argv[0]);
        return 2;
    }
    pid = strtol(argv[1], NULL, 10);
    if (pid <= 1 || argv[2][0] != '/' || strlen(argv[2]) > 1023)
        return 2;
#ifdef MADEINHEAVEN_UI_LOADER
    if (!strcmp(argv[3], "start")) entry = "madeinheaven_ui_start";
    else if (!strcmp(argv[3], "stop")) entry = "madeinheaven_ui_stop";
    else return 2;
#else
    if (!strcmp(argv[3], "probe")) entry = "madeinheaven_audio_probe";
    else if (!strcmp(argv[3], "install")) entry = "madeinheaven_audio_install";
    else if (!strcmp(argv[3], "status")) entry = "madeinheaven_audio_status";
    else if (!strcmp(argv[3], "stop") || release) entry = "madeinheaven_audio_stop";
    else return 2;
    if (release || !strcmp(argv[3], "install")) {
        node_address = cm_process_symbol(pid, argv[2], "cm_fd", &node_size, NULL);
        installed_address = cm_process_symbol(pid, argv[2], "cm_installed", &installed_size, NULL);
        close_fn = cm_process_symbol(pid, "/libc.so", "close", NULL, NULL);
        if (release && (!node_address || node_size != sizeof(node_value) ||
                        !installed_address || installed_size != sizeof(installed) || !close_fn)) {
            fprintf(stderr, "cannot validate resident audio connection symbols\n");
            return 1;
        }
    }
#endif
    mmap_fn = cm_process_symbol(pid, "/libc.so", "mmap", NULL, NULL);
    munmap_fn = cm_process_symbol(pid, "/libc.so", "munmap", NULL, NULL);
    dlopen_fn = cm_process_symbol(pid, "/linker64", "__loader_dlopen", NULL, NULL);
    dlsym_fn = cm_process_symbol(pid, "/linker64", "__loader_dlsym", NULL, NULL);
    dlerror_fn = cm_process_symbol(pid, "/libdl.so", "dlerror", NULL, NULL);
    if (!mmap_fn || !munmap_fn || !dlopen_fn || !dlsym_fn || !dlerror_fn) {
        fprintf(stderr, "cannot resolve target libc/libdl symbols\n");
        return 1;
    }
    printf("pid=%d mmap=0x%lx dlopen=0x%lx dlsym=0x%lx entry=%s\n", pid,
            (unsigned long)mmap_fn, (unsigned long)dlopen_fn,
            (unsigned long)dlsym_fn, entry);
    snprintf(mem_path, sizeof(mem_path), "/proc/%d/mem", pid);
    fd = open(mem_path, O_RDWR | O_CLOEXEC);
    if (fd < 0 || ptrace(PTRACE_SEIZE, pid, NULL, NULL)) {
        perror("attach/open target memory");
        goto done;
    }
    attached = true;
    if (ptrace(PTRACE_INTERRUPT, pid, NULL, NULL) || cm_wait(pid, &status) ||
        !WIFSTOPPED(status) || cm_regs_get(pid, &saved))
        goto done;
    have_regs = true;
    if (ptrace(PTRACE_GETREGSET, pid, (void *)NT_FPREGSET, &fp)) {
        perror("save target FP registers");
        goto done;
    }
    have_fp = true;
    args[0] = 0; args[1] = 1024 * 1024; args[2] = PROT_READ | PROT_WRITE;
    args[3] = MAP_PRIVATE | MAP_ANONYMOUS; args[4] = (uint64_t)-1; args[5] = 0;
    if (cm_call(pid, &saved, 0, mmap_fn, args, 6, &memory) ||
        memory == (uint64_t)MAP_FAILED || !memory)
        goto done;
    if (cm_memory(fd, memory, argv[2], strlen(argv[2]) + 1, true))
        goto done;
    args[0] = memory; args[1] = RTLD_NOW | RTLD_GLOBAL; args[2] = saved.pc;
    if (strcmp(argv[3], "probe") && strcmp(argv[3], "install") && strcmp(argv[3], "start"))
        args[1] |= RTLD_NOLOAD;
    if (cm_call(pid, &saved, memory + 1024 * 1024 - 16, dlopen_fn, args, 3, &handle))
        goto done;
    if (!handle) {
        if (!cm_call(pid, &saved, memory + 1024 * 1024 - 16, dlerror_fn, NULL, 0, &result) && result &&
            !cm_memory(fd, result, text, sizeof(text) - 1, false)) {
            text[sizeof(text) - 1] = 0;
            fprintf(stderr, "dlopen failed: %s\n", text);
        }
        goto done;
    }
    if (cm_memory(fd, memory, (void *)entry, strlen(entry) + 1, true))
        goto done;
#ifndef MADEINHEAVEN_UI_LOADER
    if (!strcmp(argv[3], "install") && node_address && installed_address &&
        node_size == sizeof(node_value) && installed_size == sizeof(installed)) {
        if (cm_memory(fd, node_address, &node_value, sizeof(node_value), false) ||
            cm_memory(fd, installed_address, &installed, sizeof(installed), false))
            goto done;
        if (!installed && node_value == INT_MAX) {
            node_value = -1;
            if (cm_memory(fd, node_address, &node_value, sizeof(node_value), true)) goto done;
        }
    }
#endif
    args[0] = handle; args[1] = memory; args[2] = saved.pc;
    if (cm_call(pid, &saved, memory + 1024 * 1024 - 16, dlsym_fn, args, 3, &function) || !function)
        goto done;
    args[0] = memory + 4096; args[1] = sizeof(text);
    if (cm_call(pid, &saved, memory + 1024 * 1024 - 16, function, args, 2, &result))
        goto done;
    if (cm_memory(fd, memory + 4096, text, sizeof(text) - 1, false))
        goto done;
    text[sizeof(text) - 1] = 0;
    printf("agent_return=%d\n%s\n", (int32_t)result, text);
#ifndef MADEINHEAVEN_UI_LOADER
    if (release && !(int32_t)result) {
        char link_path[96], link_value[PATH_MAX];
        ssize_t link_size;
        if (!strstr(text, "hooks_installed=0\n") || !strstr(text, "patches_live=0\n") ||
            cm_memory(fd, installed_address, &installed, sizeof(installed), false) || installed ||
            cm_memory(fd, node_address, &node_value, sizeof(node_value), false)) goto done;
        if (node_value >= 0 && node_value != INT_MAX) {
            int released_fd = node_value;
            snprintf(link_path, sizeof(link_path), "/proc/%d/fd/%d", pid, released_fd);
            link_size = readlink(link_path, link_value, sizeof(link_value) - 1);
            if (link_size < 0) goto done;
            link_value[link_size] = 0;
            if (strcmp(link_value, "/dev/madeinheaven")) {
                fprintf(stderr, "refusing to close unrelated fd: %s\n", link_value);
                goto done;
            }
            /* Stop cannot unmap the DSO: other threads may still return to it. */
            node_value = INT_MAX;
            if (cm_memory(fd, node_address, &node_value, sizeof(node_value), true)) goto done;
            args[0] = released_fd;
            if (cm_call(pid, &saved, memory + 1024 * 1024 - 16, close_fn, args, 1, &result))
                goto done;
            printf("released_node_fd=%d close_result=%d\n", released_fd, (int32_t)result);
        }
    }
#endif
    exit_code = (int32_t)result ? 1 : 0;
done:
    /* PTRACE_SETREGSET on a running tracee fails with ESRCH. Always regain its
     * stop before cleanup, especially after a timed-out injected call. */
    if (attached && !cm_stopped) {
        if (ptrace(PTRACE_INTERRUPT, pid, NULL, NULL))
            perror("interrupt before restore");
        if (cm_wait(pid, &status) || !cm_stopped)
            fprintf(stderr, "target did not stop for restoration\n");
    }
    if (attached && memory && memory != (uint64_t)MAP_FAILED && have_regs) {
        args[0] = memory; args[1] = 1024 * 1024;
        if (cm_call(pid, &saved, 0, munmap_fn, args, 2, &result))
            fprintf(stderr, "scratch unmap failed\n");
    }
    if (attached && have_fp && ptrace(PTRACE_SETREGSET, pid, (void *)NT_FPREGSET, &fp))
        perror("restore FP registers");
    if (attached && have_regs && cm_regs_set(pid, &saved))
        perror("restore registers");
    if (attached && ptrace(PTRACE_DETACH, pid, NULL, NULL))
        perror("detach target");
    if (fd >= 0)
        close(fd);
    return exit_code;
}
