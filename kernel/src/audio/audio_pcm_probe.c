/* SPDX-License-Identifier: GPL-2.0 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    setvbuf(stdout, NULL, _IONBF, 0);
    void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!library) { fprintf(stderr, "%s\n", dlerror()); return 2; }
    int (*test)(char *, size_t) = (void *)dlsym(library, "madeinheaven_audio_selftest");
    if (!test) { fprintf(stderr, "%s\n", dlerror()); return 2; }
    char text[2048] = {0};
    uint64_t before, after, frequency;
    __asm__ volatile("isb; mrs %0, cntvct_el0; mrs %1, cntfrq_el0"
                     : "=r"(before), "=r"(frequency));
    int result = test(text, sizeof(text));
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(after));
    printf("return=%d\nphysical_ms=%.3f\n%s", result,
           (after - before) * 1000. / frequency, text);
    dlclose(library);
    return result ? 1 : 0;
}
