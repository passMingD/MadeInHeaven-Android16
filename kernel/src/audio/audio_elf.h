/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MADEINHEAVEN_AUDIO_ELF_H
#define MADEINHEAVEN_AUDIO_ELF_H

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

struct cm_elf {
    unsigned char *data;
    size_t size;
    const Elf64_Ehdr *header;
    const Elf64_Shdr *sections;
};

static bool cm_elf_range(const struct cm_elf *e, uint64_t offset, uint64_t size)
{
    return offset <= e->size && size <= e->size - offset;
}

static int cm_elf_open(struct cm_elf *e, const char *path)
{
    struct stat st;
    int fd = open(path, O_RDONLY | O_CLOEXEC);

    memset(e, 0, sizeof(*e));
    if (fd < 0)
        return -1;
    if (fstat(fd, &st) || st.st_size < (off_t)sizeof(Elf64_Ehdr)) {
        close(fd);
        return -1;
    }
    e->size = st.st_size;
    e->data = mmap(NULL, e->size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (e->data == MAP_FAILED) {
        e->data = NULL;
        return -1;
    }
    e->header = (const void *)e->data;
    if (memcmp(e->header->e_ident, ELFMAG, SELFMAG) ||
        e->header->e_ident[EI_CLASS] != ELFCLASS64 ||
        e->header->e_ident[EI_DATA] != ELFDATA2LSB ||
        e->header->e_machine != EM_AARCH64 ||
        e->header->e_shentsize != sizeof(Elf64_Shdr) ||
        !cm_elf_range(e, e->header->e_shoff,
                      (uint64_t)e->header->e_shnum * sizeof(Elf64_Shdr))) {
        munmap(e->data, e->size);
        e->data = NULL;
        errno = ENOEXEC;
        return -1;
    }
    e->sections = (const void *)(e->data + e->header->e_shoff);
    return 0;
}

static void cm_elf_close(struct cm_elf *e)
{
    if (e->data)
        munmap(e->data, e->size);
    memset(e, 0, sizeof(*e));
}

static uintptr_t cm_elf_symbol(const struct cm_elf *e, const char *name,
                              size_t *size)
{
    unsigned int i;

    for (i = 0; i < e->header->e_shnum; i++) {
        const Elf64_Shdr *s = &e->sections[i], *strings;
        size_t n;

        if (s->sh_type != SHT_DYNSYM && s->sh_type != SHT_SYMTAB)
            continue;
        if (s->sh_entsize != sizeof(Elf64_Sym) ||
            s->sh_link >= e->header->e_shnum ||
            !cm_elf_range(e, s->sh_offset, s->sh_size))
            continue;
        strings = &e->sections[s->sh_link];
        if (!cm_elf_range(e, strings->sh_offset, strings->sh_size))
            continue;
        for (n = 0; n < s->sh_size / sizeof(Elf64_Sym); n++) {
            const Elf64_Sym *sym = (const void *)(e->data + s->sh_offset +
                                                  n * sizeof(*sym));
            const char *text;
            if (sym->st_shndx == SHN_UNDEF || sym->st_name >= strings->sh_size)
                continue;
            text = (const char *)e->data + strings->sh_offset + sym->st_name;
            if (!memchr(text, 0, strings->sh_size - sym->st_name) || strcmp(text, name))
                continue;
            if (size)
                *size = sym->st_size;
            return sym->st_value;
        }
    }
    return 0;
}

static uintptr_t cm_process_symbol(pid_t pid, const char *library,
                                  const char *symbol, size_t *size,
                                  char *resolved_path)
{
    char maps[64], line[PATH_MAX + 256], path[PATH_MAX], permissions[8];
    unsigned long start, end, offset;
    FILE *file;
    uintptr_t result = 0;

    snprintf(maps, sizeof(maps), "/proc/%d/maps", pid);
    file = fopen(maps, "re");
    if (!file)
        return 0;
    while (fgets(line, sizeof(line), file)) {
        struct cm_elf e;
        uintptr_t value;
        path[0] = 0;
        if (sscanf(line, "%lx-%lx %7s %lx %*s %*s %4095s",
                   &start, &end, permissions, &offset, path) != 5 || offset ||
            path[0] != '/' || (library && !strstr(path, library)))
            continue;
        if (cm_elf_open(&e, path))
            continue;
        value = cm_elf_symbol(&e, symbol, size);
        cm_elf_close(&e);
        if (!value)
            continue;
        result = start + value;
        if (resolved_path)
            snprintf(resolved_path, PATH_MAX, "%s", path);
        break;
    }
    fclose(file);
    return result;
}

#endif
