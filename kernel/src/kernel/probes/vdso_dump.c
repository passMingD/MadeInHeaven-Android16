#include <errno.h>
#include <stdio.h>
#include <sys/auxv.h>

int main(void)
{
    unsigned long address = getauxval(AT_SYSINFO_EHDR);
    if (!address) {
        perror("AT_SYSINFO_EHDR");
        return 1;
    }
    return fwrite((const void *)address, 1, 4096, stdout) == 4096 ? 0 : 1;
}
