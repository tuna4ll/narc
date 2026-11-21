#include "libc.h"

#define AT_PHDR   3
#define AT_PAGESZ 6
#define AT_ENTRY  9

void _start(void);

static int fail(const char *why) {
    print("tls: fail ");
    print(why);
    print("\n");
    return 1;
}

static long fs_read(void) {
    long v;
    __asm__ volatile ("mov %%fs:0, %0" : "=r"(v));
    return v;
}

static void fs_write(long v) {
    __asm__ volatile ("mov %0, %%fs:0" : : "r"(v) : "memory");
}

int main(int argc, char **argv, char **envp) {
    if (argv[argc] != 0)
        return fail("argv not null ended");

    while (*envp != 0)
        envp++;
    unsigned long *aux = (unsigned long *)(envp + 1);
    int seen = 0;
    for (; aux[0] != 0; aux += 2) {
        if (aux[0] == AT_PAGESZ && aux[1] == 4096)
            seen |= 1;
        if (aux[0] == AT_ENTRY && aux[1] == (unsigned long)_start)
            seen |= 2;
        if (aux[0] == AT_PHDR && *(unsigned int *)aux[1] == 1)
            seen |= 4;
    }
    if (seen != 7)
        return fail("auxv");

    long *page = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((long)page < 0 || arch_prctl(ARCH_SET_FS, (unsigned long)page) != 0)
        return fail("set fs");
    if (arch_prctl(ARCH_SET_FS, 0xFFFF800000000000ul) >= 0)
        return fail("kernel fs accepted");

    // the child writes its own value while we sleep
    long mine = argc > 1 ? 2 : 1;
    fs_write(mine);

    long pid = -1;
    if (argc == 1)
        pid = spawn("tls child");
    sleep(argc > 1 ? 100 : 50);

    if (fs_read() != mine || page[0] != mine)
        return fail("fs clobbered");

    if (argc == 1) {
        int code;
        if (pid < 0 || wait(pid, &code) < 0 || code != 0)
            return fail("child");
        print("tls: ok\n");
    }
    return 0;
}
