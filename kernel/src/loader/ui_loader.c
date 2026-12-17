/* SPDX-License-Identifier: GPL-2.0 */
#define MADEINHEAVEN_UI_LOADER 1
#define main cm_ui_inject_main
#include "audio_loader.c"
#undef main
#include <dirent.h>
#include <sys/timerfd.h>
#include <sys/xattr.h>
#include <sys/syscall.h>

#define CM_UI_HOME "/data/adb/madeinheaven/"
static pid_t cm_find_process(const char *name)
{
    DIR *directory = opendir("/proc");
    struct dirent *entry;
    pid_t found = 0;
    if (!directory) return 0;
    while ((entry = readdir(directory))) {
        char path[96], comm[256];
        FILE *file;
        pid_t number = atoi(entry->d_name);
        if (number <= 1) continue;
        snprintf(path, sizeof(path), "/proc/%d/cmdline", number);
        file = fopen(path, "re");
        if (!file) continue;
        size_t size = fread(comm, 1, sizeof(comm) - 1, file);
        fclose(file);
        comm[size] = 0;
        const char *base = strrchr(comm, '/');
        if (!strcmp(base ? base + 1 : comm, name)) { found = number; break; }
    }
    closedir(directory);
    return found;
}

static int cm_node_command(const char *text)
{
    int fd = open("/dev/madeinheaven", O_WRONLY | O_CLOEXEC);
    ssize_t result;
    if (fd < 0) return -1;
    result = write(fd, text, strlen(text));
    close(fd);
    if (result != (ssize_t)strlen(text)) {
        fprintf(stderr, "command failed %s errno=%d\n", text, errno);
        return -1;
    }
    return 0;
}

static int cm_install_file(const char *source, const char *destination,
                           const char *label, mode_t mode)
{
    char buffer[32768];
    int in = open(source, O_RDONLY | O_CLOEXEC);
    int out = open(destination, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    ssize_t size;
    if (out < 0 && errno == EEXIST) {
        if (in >= 0) close(in);
        return 0;
    }
    if (in < 0 || out < 0) goto failed;
    while ((size = read(in, buffer, sizeof(buffer))) > 0) {
        ssize_t position = 0;
        while (position < size) {
            ssize_t sent = write(out, buffer + position, size - position);
            if (sent <= 0) goto failed;
            position += sent;
        }
    }
    if (size < 0 || fchmod(out, mode) ||
        fsetxattr(out, "security.selinux", label, strlen(label) + 1, 0)) goto failed;
    close(in); close(out);
    return 0;
failed:
    fprintf(stderr, "install %s: %s\n", destination, strerror(errno));
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    return -1;
}

static int cm_audio_action(pid_t number, const char *action)
{
    int status;
    char pid[32];
    pid_t child = fork();
    if (child < 0) return -1;
    if (!child) {
        snprintf(pid, sizeof(pid), "%d", number);
        execl(CM_UI_HOME "madeinheaven-audio-loader", "madeinheaven-audio-loader", pid,
              "/dev/madeinheaven_audio-67.so", action, NULL);
        _exit(127);
    }
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}

static int cm_prepare_timerfd(void)
{
    struct itimerspec timer = { .it_interval.tv_sec = 1, .it_value.tv_sec = 1 };
    struct itimerspec current;
    char status[4096];
    int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    ssize_t size;
    if (fd < 0) return -1;
    int result = timerfd_settime(fd, 0, &timer, NULL);
    if (!result) result = timerfd_gettime(fd, &current);
    close(fd);
    if (result) return -1;
    fd = open("/dev/madeinheaven", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size = read(fd, status, sizeof(status) - 1);
    close(fd);
    if (size <= 0) return -1;
    status[size] = 0;
    if (!strstr(status, "timerfd_layout_valid=1\n")) {
        fprintf(stderr, "timerfd layout validation incomplete\n");
        return -1;
    }
    printf("timerfd_layout_valid=1\n");
    return 0;
}

static int cm_wait_ui_stopped(pid_t system)
{
    char directory_name[96];
    uint64_t deadline = cm_physical_ns() + 5000000000ULL;
    snprintf(directory_name, sizeof(directory_name), "/proc/%d/task", system);
    do {
        DIR *directory = opendir(directory_name);
        struct dirent *entry;
        bool running = false;
        if (!directory) return errno == ENOENT ? 0 : -1;
        while ((entry = readdir(directory))) {
            char path[384], name[64];
            if (entry->d_name[0] == '.') continue;
            snprintf(path, sizeof(path), "%s/%s/comm", directory_name, entry->d_name);
            FILE *file = fopen(path, "re");
            if (!file) continue;
            bool read_name = fgets(name, sizeof(name), file) != NULL;
            fclose(file);
            /* Thread names are truncated to 15 bytes by the kernel; match the
             * shared prefix so both UI and haptic threads are detected. */
            if (read_name && !strncmp(name, "MadeInHeaven", strlen("MadeInHeaven"))) {
                running = true;
                break;
            }
        }
        closedir(directory);
        if (!running) return 0;
        usleep(2000);
    } while (cm_physical_ns() < deadline);
    errno = ETIMEDOUT;
    return -1;
}

static int cm_delete_module(void)
{
    uint64_t deadline = cm_physical_ns() + 5000000000ULL;
    do {
        /* Never force removal while an ioctl or audio callback owns a reference. */
        if (!syscall(__NR_delete_module, "madeinheaven", O_NONBLOCK)) return 0;
        if (errno != EBUSY && errno != EWOULDBLOCK) break;
        usleep(2000);
    } while (cm_physical_ns() < deadline);
    perror("delete_module madeinheaven");
    return -1;
}

int main(int argc, char **argv)
{
    const char *domain = "u:r:ksu:s0";
    const char *label = "u:object_r:madeinheaven_audio_device:s0";
    char number[32], command[96];
    char *arguments[] = { argv[0], number, "/dev/libmadeinheaven_ui-105.so", NULL, NULL };
    pid_t system, audio, backend;
    int fd, result;
    bool start, unload;
    if (argc != 2 || (strcmp(argv[1], "start") && strcmp(argv[1], "stop") &&
                     strcmp(argv[1], "unload"))) return 2;
    start = !strcmp(argv[1], "start");
    unload = !strcmp(argv[1], "unload");
    /* The kernel launches this helper; its privileges stay out of the UI VM. */
    fd = open("/proc/self/attr/current", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) { write(fd, domain, strlen(domain)); close(fd); }
    fd = open("/dev/madeinheaven-ui-helper.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd >= 0) { dup2(fd, STDOUT_FILENO); dup2(fd, STDERR_FILENO); close(fd); }
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("madeinheaven UI helper action=%s uid=%d\n", argv[1], getuid());
    system = cm_find_process("system_server");
    audio = cm_find_process("audioserver");
    backend = cm_find_process("android.hardware.audio.service.mediatek");
    printf("system=%d audio=%d backend=%d\n", system, audio, backend);
    if (!system) {
        if (unload) cm_node_command("ui unload cancel");
        return 1;
    }
    if (start) {
        if (!audio) { fprintf(stderr, "audioserver not found\n"); return 1; }
        if (cm_install_file(CM_UI_HOME "libmadeinheaven_ui-105.so", "/dev/libmadeinheaven_ui-105.so",
                             "u:object_r:system_lib_file:s0", 0444) ||
            cm_install_file(CM_UI_HOME "madeinheaven-ui-105.dex", "/dev/madeinheaven-ui-105.dex",
                             "u:object_r:system_file:s0", 0444) ||
            cm_install_file(CM_UI_HOME "libmadeinheaven_audio-67.so", "/dev/madeinheaven_audio-67.so",
                             "u:object_r:system_lib_file:s0", 0444)) return 1;
        if (chown("/dev/madeinheaven", 0, 1005) || chmod("/dev/madeinheaven", 0640) ||
            setxattr("/dev/madeinheaven", "security.selinux", label, strlen(label) + 1, 0)) return 1;
        if (cm_prepare_timerfd()) return 1;
        snprintf(command, sizeof(command), "ui service %d", system);
        if (cm_node_command(command)) return 1;
        snprintf(command, sizeof(command), "audio service %d", audio);
        if (cm_node_command(command)) return 1;
        if (backend) {
            snprintf(command, sizeof(command), "audio backend %d", backend);
            if (cm_node_command(command)) return 1;
        }
        result = cm_audio_action(audio, "install");
        printf("audio_install=%d\n", result);
        if (result || cm_node_command("audio on")) return 1;
        if (cm_node_command("refresh on") || cm_node_command("wallclock on")) return 1;
    }
    snprintf(number, sizeof(number), "%d", system);
    if (unload && cm_node_command("restore")) goto unload_failed;
    arguments[3] = start ? "start" : "stop";
    result = cm_ui_inject_main(4, arguments);
    if (!start) {
        if (result || cm_wait_ui_stopped(system)) {
            fprintf(stderr, "UI removal did not finish: %s\n", strerror(errno));
            if (unload) goto unload_failed;
            return 1;
        }
        cm_node_command("audio off");
        int release = audio ? cm_audio_action(audio, "release") : 0;
        printf("audio_release=%d\n", release);
        if (release) {
            if (unload) goto unload_failed;
            return 1;
        }
        if (unload) {
            if (cm_delete_module()) goto unload_failed;
            puts("madeinheaven unloaded; framework UI and audio hooks released");
        }
    }
    printf("ui_injection_result=%d\n", result);
    return result;
unload_failed:
    cm_node_command("ui unload cancel");
    fprintf(stderr, "unload failed; module kept loaded, see this log\n");
    /* Bring the controls back without restarting any Android service. */
    arguments[3] = "start";
    snprintf(number, sizeof(number), "%d", system);
    cm_ui_inject_main(4, arguments);
    return 1;
}
