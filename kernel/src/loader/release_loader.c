/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/system_properties.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <zlib.h>

#define CM_HOME "/data/adb/madeinheaven"
#define CM_HELPER "/dev/madeinheaven-ui-loader-104"
struct cm_payload {
    const char *name;
    const unsigned char *data;
    size_t compressed, original;
    unsigned long checksum;
    mode_t mode;
    bool device_directory;
    const char *label;
};
#include "release_payload.h"
#include "module_trailer.h"

static uint64_t cm_physical_ns(void)
{
    uint64_t ticks, frequency;
    __asm__ volatile("isb; mrs %0, cntvct_el0; mrs %1, cntfrq_el0"
                     : "=r"(ticks), "=r"(frequency));
    return (unsigned __int128)ticks * 1000000000 / frequency;
}

static int cm_directory(const char *name, bool create)
{
    struct stat st;
    if (create && mkdir(name, 0700) && errno != EEXIST) return -1;
    int fd = open(name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    if (fstat(fd, &st) || st.st_uid != 0 || (st.st_mode & 0022)) {
        close(fd); errno = EPERM; return -1;
    }
    return fd;
}

static int cm_extract(const struct cm_payload *entry, int home, int dev)
{
    char temporary[160];
    unsigned char *data = malloc(entry->original);
    uLongf length = entry->original;
    int directory = entry->device_directory ? dev : home;
    int fd = -1, result = -1;
    if (!data) return -1;
    if (uncompress(data, &length, entry->data, entry->compressed) != Z_OK ||
        length != entry->original || crc32(0, data, length) != entry->checksum) {
        fprintf(stderr, "payload check failed: %s\n", entry->name);
        errno = EILSEQ; goto done;
    }
    snprintf(temporary, sizeof(temporary), ".%s.%d.tmp", entry->name, getpid());
    fd = openat(directory, temporary, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) goto done;
    for (size_t offset = 0; offset < length;) {
        ssize_t sent = write(fd, data + offset, length - offset);
        if (sent < 0 && errno == EINTR) continue;
        if (sent <= 0) goto remove;
        offset += sent;
    }
    if (fchmod(fd, entry->mode) || (entry->label &&
        fsetxattr(fd, "security.selinux", entry->label, strlen(entry->label) + 1, 0)) ||
        fsync(fd)) goto remove;
    if (renameat(directory, temporary, directory, entry->name)) goto remove;
    result = 0;
remove:
    if (result) unlinkat(directory, temporary, 0);
done:
    if (fd >= 0) close(fd);
    free(data);
    return result;
}

static int cm_run_policy(void)
{
    int status;
    pid_t child = fork();
    if (child < 0) return -1;
    if (!child) {
        execl("/data/adb/ksud", "ksud", "sepolicy", "apply",
              CM_HOME "/runtime-policy-103.txt", NULL);
        perror("ksud sepolicy apply"); _exit(127);
    }
    pid_t waited;
    do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
    if (waited != child || !WIFEXITED(status) || WEXITSTATUS(status)) {
        errno = EACCES; return -1;
    }
    return 0;
}

static int cm_read_status(char *text, size_t capacity)
{
    int fd = open("/dev/madeinheaven", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t size = read(fd, text, capacity - 1);
    close(fd);
    if (size <= 0) return -1;
    text[size] = 0;
    return 0;
}

static bool cm_value(const char *text, const char *line)
{
    size_t length = strlen(line);
    for (const char *p = text; p && *p; p = strchr(p, '\n')) {
        if (*p == '\n') p++;
        if (!strncmp(p, line, length) && p[length] == '\n') return true;
    }
    return false;
}

int main(int argc, char **argv)
{
    struct utsname kernel;
    struct cm_module_trailer target;
    unsigned char *module_blob = NULL;
    char text[4096] = {0};
    int home = -1, dev = -1, lock = -1, module = -1, result = 1;
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc == 2 && !strcmp(argv[1], "--target")) {
        if (cm_read_module(&target, NULL)) { perror("embedded kernel module"); return 1; }
        printf("%s\n", target.release);
        return 0;
    }
    if (argc != 1) { fprintf(stderr, "Run this ELF directly as root, without arguments.\n"); return 2; }
    if (geteuid()) { fprintf(stderr, "Root is required.\n"); return 1; }
    if (uname(&kernel)) { perror("uname"); return 1; }
    if (cm_read_module(&target, NULL)) { perror("embedded kernel module"); return 1; }
    if (strcmp(kernel.release, target.release)) {
        fprintf(stderr, "Kernel build mismatch: %s; expected %s\n", kernel.release, target.release);
        return 1;
    }
    if (!access("/sys/module/madeinheaven", F_OK)) {
        fprintf(stderr, "madeinheaven is already loaded. Unload the running version first.\n");
        return 1;
    }
    if (access("/data/adb/ksud", X_OK)) { perror("KernelSU ksud"); return 1; }
    home = cm_directory(CM_HOME, true);
    dev = cm_directory("/dev", false);
    if (home < 0 || dev < 0) { perror("payload directory"); goto done; }
    lock = openat(home, ".loader.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) { perror("loader lock"); goto done; }
    if (!access("/sys/module/madeinheaven", F_OK)) {
        fprintf(stderr, "madeinheaven was loaded by another process.\n"); goto done;
    }
    if (cm_read_module(&target, &module_blob)) { perror("embedded kernel module"); goto done; }
    const struct cm_payload target_module = {
        "madeinheaven-104.ko", module_blob, target.compressed, target.original,
        target.crc, 0600, false, NULL
    };
    if (cm_extract(&target_module, home, dev)) { perror("target kernel module"); goto done; }
    /* Create the label before extracting the executable used by the kernel. */
    for (size_t i = 0; i < sizeof(cm_payloads)/sizeof(cm_payloads[0]); i++) {
        if (!cm_payloads[i].device_directory && cm_extract(&cm_payloads[i], home, dev)) {
            perror(cm_payloads[i].name); goto done;
        }
    }
    if (cm_run_policy()) { perror("runtime SELinux policy"); goto done; }
    for (size_t i = 0; i < sizeof(cm_payloads)/sizeof(cm_payloads[0]); i++) {
        if (cm_payloads[i].device_directory && cm_extract(&cm_payloads[i], home, dev)) {
            perror(cm_payloads[i].name); goto done;
        }
    }
    module = openat(home, "madeinheaven-104.ko", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (module < 0) { perror("module payload"); goto done; }
    if (syscall(__NR_finit_module, module, "ui_helper=" CM_HELPER, 0)) {
        perror("finit_module madeinheaven"); goto done;
    }
    close(module); module = -1;
    puts("madeinheaven loaded; waiting for framework UI and audio attachment...");
    uint64_t deadline = cm_physical_ns() + 60000000000ULL;
    do {
        if (!cm_read_status(text, sizeof(text))) {
            if (cm_value(text, "ui_helper_result=0") && cm_value(text, "ui_state=1") &&
                cm_value(text, "audio_attached=1") && cm_value(text, "refresh_compensation=1")) {
                puts("madeinheaven ready: expanded controls, physical UI refresh, audio sync enabled.");
                result = 0; goto done;
            }
            const char *helper = strstr(text, "\nui_helper_result=");
            if (helper && atoi(helper + strlen("\nui_helper_result=")) != -EAGAIN &&
                atoi(helper + strlen("\nui_helper_result=")) != 0) break;
            if (cm_value(text, "ui_state=-1")) break;
        }
        usleep(10000);
    } while (cm_physical_ns() < deadline);
    fprintf(stderr, "Module is loaded, but attachment did not complete.\n"
            "Inspect /dev/madeinheaven-ui-helper.log and /dev/madeinheaven.\n%s\n", text);
done:
    free(module_blob);
    if (module >= 0) close(module);
    if (lock >= 0) close(lock);
    if (dev >= 0) close(dev);
    if (home >= 0) close(home);
    return result;
}
