/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <android/log.h>
#include "ui_wire.h"

static JavaVM *cm_ui_vm;
static jclass cm_ui_class;
static atomic_int cm_ui_starting;

static jlong cm_ui_physical(JNIEnv *env, jclass cls)
{
    uint64_t ticks, frequency;
    (void)env; (void)cls;
    __asm__ volatile("isb; mrs %0, cntvct_el0; mrs %1, cntfrq_el0"
                     : "=r"(ticks), "=r"(frequency));
    return (unsigned __int128)ticks * 1000000000 / frequency;
}

static int cm_ui_open(void)
{
    return open("/dev/madeinheaven", O_RDONLY | O_CLOEXEC);
}

static jint cm_ui_thread(JNIEnv *env, jclass cls)
{
    int fd = cm_ui_open(), result;
    (void)env; (void)cls;
    if (fd < 0) return -errno;
    result = ioctl(fd, CM_UI_THREAD);
    if (result) result = -errno;
    close(fd);
    return result;
}

static jint cm_ui_command(JNIEnv *env, jclass cls, jstring command)
{
    struct cm_ui_command value = {0};
    const char *text;
    int fd, result;
    (void)cls;
    if (!command) return -EINVAL;
    text = (*env)->GetStringUTFChars(env, command, NULL);
    if (!text) return -ENOMEM;
    if (strlen(text) >= sizeof(value.text)) {
        (*env)->ReleaseStringUTFChars(env, command, text);
        return -EINVAL;
    }
    memcpy(value.text, text, strlen(text));
    (*env)->ReleaseStringUTFChars(env, command, text);
    fd = cm_ui_open();
    if (fd < 0) return -errno;
    result = ioctl(fd, CM_UI_COMMAND, &value);
    if (result) result = -errno;
    close(fd);
    return result;
}

static jstring cm_ui_status(JNIEnv *env, jclass cls)
{
    char text[4096];
    int fd = cm_ui_open();
    ssize_t size;
    (void)cls;
    if (fd < 0) return NULL;
    size = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (size <= 0) return NULL;
    text[size] = 0;
    return (*env)->NewStringUTF(env, text);
}

static void cm_ui_report(JNIEnv *env, jclass cls, jint state, jint layer, jstring detail)
{
    struct cm_ui_report value = { .state = state, .layer = layer };
    const char *text;
    int fd;
    (void)cls;
    if (detail) {
        text = (*env)->GetStringUTFChars(env, detail, NULL);
        if (text) {
            snprintf(value.detail, sizeof(value.detail), "%s", text);
            (*env)->ReleaseStringUTFChars(env, detail, text);
        }
    }
    __android_log_print(state < 0 ? ANDROID_LOG_ERROR : ANDROID_LOG_INFO,
                        "MadeInHeavenUI", "state=%d layer=%d %s", state, layer, value.detail);
    fd = cm_ui_open();
    if (fd < 0) return;
    ioctl(fd, CM_UI_REPORT, &value);
    close(fd);
}

static const JNINativeMethod cm_ui_methods[] = {
    { "physicalNanos", "()J", (void *)cm_ui_physical },
    { "registerThread", "()I", (void *)cm_ui_thread },
    { "command", "(Ljava/lang/String;)I", (void *)cm_ui_command },
    { "status", "()Ljava/lang/String;", (void *)cm_ui_status },
    { "report", "(IILjava/lang/String;)V", (void *)cm_ui_report },
};

static int cm_ui_load_class(JNIEnv *env)
{
    jclass loader_type = (*env)->FindClass(env, "java/lang/ClassLoader");
    if (!loader_type) return -1;
    jmethodID system_loader = (*env)->GetStaticMethodID(env, loader_type,
        "getSystemClassLoader", "()Ljava/lang/ClassLoader;");
    if (!system_loader) return -1;
    jobject parent = (*env)->CallStaticObjectMethod(env, loader_type, system_loader);
    if ((*env)->ExceptionCheck(env) || !parent) return -1;
    jclass dex_type = (*env)->FindClass(env, "dalvik/system/DexClassLoader");
    if (!dex_type) return -1;
    jmethodID constructor = (*env)->GetMethodID(env, dex_type, "<init>",
        "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/ClassLoader;)V");
    if (!constructor) return -1;
    jstring path = (*env)->NewStringUTF(env, "/dev/madeinheaven-ui-105.dex");
    jobject loader = (*env)->NewObject(env, dex_type, constructor, path, NULL, NULL, parent);
    if ((*env)->ExceptionCheck(env) || !loader) return -1;
    jmethodID load = (*env)->GetMethodID(env, loader_type, "loadClass",
        "(Ljava/lang/String;)Ljava/lang/Class;");
    if (!load) return -1;
    jstring name = (*env)->NewStringUTF(env, "org.madeinheaven.overlay.Controls");
    jclass type = (jclass)(*env)->CallObjectMethod(env, loader, load, name);
    if ((*env)->ExceptionCheck(env) || !type) return -1;
    if ((*env)->RegisterNatives(env, type, cm_ui_methods,
                                sizeof(cm_ui_methods) / sizeof(cm_ui_methods[0]))) return -1;
    cm_ui_class = (*env)->NewGlobalRef(env, type);
    return cm_ui_class ? 0 : -1;
}

static void *cm_ui_worker(void *argument)
{
    JNIEnv *env = NULL;
    JavaVMAttachArgs args = { JNI_VERSION_1_6, "madeinheaven-ui-bootstrap", NULL };
    bool stop = argument != NULL;
    jmethodID entry;
    if ((*cm_ui_vm)->AttachCurrentThread(cm_ui_vm, &env, &args) != JNI_OK) goto done;
    if (!cm_ui_class && cm_ui_load_class(env)) goto exception;
    entry = (*env)->GetStaticMethodID(env, cm_ui_class, stop ? "stop" : "start", "()V");
    if (!entry) goto exception;
    (*env)->CallStaticVoidMethod(env, cm_ui_class, entry);
exception:
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
        __android_log_print(ANDROID_LOG_ERROR, "MadeInHeavenUI", "framework bootstrap failed");
    }
    (*cm_ui_vm)->DetachCurrentThread(cm_ui_vm);
done:
    atomic_store(&cm_ui_starting, 0);
    return NULL;
}

static int cm_ui_schedule(bool stop, char *output, size_t size)
{
    typedef jint (*get_vms_fn)(JavaVM **, jsize, jsize *);
    get_vms_fn get_vms;
    pthread_t thread;
    jsize count = 0;
    int result;
    void *art;
    if (atomic_exchange(&cm_ui_starting, 1)) return -EBUSY;
    if (!cm_ui_vm) {
        get_vms = (get_vms_fn)dlsym(RTLD_DEFAULT, "JNI_GetCreatedJavaVMs");
        if (!get_vms) {
            art = dlopen("libart.so", RTLD_NOW | RTLD_NOLOAD);
            get_vms = art ? (get_vms_fn)dlsym(art, "JNI_GetCreatedJavaVMs") : NULL;
        }
        if (!get_vms || get_vms(&cm_ui_vm, 1, &count) != JNI_OK || count != 1) {
            atomic_store(&cm_ui_starting, 0);
            snprintf(output, size, "cannot locate running ART VM");
            return -ENODEV;
        }
    }
    result = pthread_create(&thread, NULL, cm_ui_worker, stop ? (void *)1 : NULL);
    if (result) {
        atomic_store(&cm_ui_starting, 0);
        return -result;
    }
    pthread_detach(thread);
    snprintf(output, size, "framework UI %s scheduled", stop ? "removal" : "injection");
    return 0;
}

__attribute__((visibility("default")))
int madeinheaven_ui_start(char *output, size_t size) { return cm_ui_schedule(false, output, size); }
__attribute__((visibility("default")))
int madeinheaven_ui_stop(char *output, size_t size) { return cm_ui_schedule(true, output, size); }
