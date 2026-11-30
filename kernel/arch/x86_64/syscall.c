#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "process.h"
#include "vmm.h"
#include "idt.h"
#include "vfs.h"
#include "mem.h"
#include "errno.h"
#include "rtc.h"

#define SYS_READ    0
#define SYS_WRITE   1
#define SYS_OPEN    2
#define SYS_CLOSE   3
#define SYS_LSEEK   8
#define SYS_MMAP    9
#define SYS_MUNMAP  11
#define SYS_IOCTL   16
#define SYS_YIELD   24
#define SYS_SLEEP   35
#define SYS_SPAWN   59
#define SYS_EXIT    60
#define SYS_WAIT    61
#define SYS_GETCWD  79
#define SYS_CHDIR   80
#define SYS_READDIR 89
#define SYS_ARCH_PRCTL 158
#define SYS_FUTEX   202
#define SYS_CLOCK_GETTIME 228

#define IO_MAX 4096
#define INT80_LENGTH 2

#define MAP_PRIVATE   0x02
#define MAP_FIXED     0x10
#define MAP_ANONYMOUS 0x20

#define ARCH_SET_FS 0x1002

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

#define TCGETS 0x5401

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_PRIVATE_FLAG 128

#define CLOCK_REALTIME  0
#define CLOCK_MONOTONIC 1

static bool copy_user_string(uint64_t addr, char *out, int max) {
    for (int i = 0; i < max; i++) {
        if (!vmm_user_ok(addr + i, 1, false))
            return false;
        out[i] = ((const char *)addr)[i];
        if (out[i] == '\0')
            return true;
    }
    return false;
}

static uint64_t sys_read(struct interrupt_frame *regs) {
    struct file *file = process_file((int)regs->rdi);
    char *buf = (char *)regs->rsi;
    // a short read is legal so big requests are cut down
    uint64_t len = regs->rdx < IO_MAX ? regs->rdx : IO_MAX;

    if (file == NULL || !vmm_user_ok(regs->rsi, len, true)) {
        regs->rax = file == NULL ? -EBADF : -EFAULT;
        return (uint64_t)regs;
    }

    int64_t n = vfs_read(file->node, file->offset, buf, len);

    // run the int again once a key arrives
    if (n == VFS_AGAIN) {
        process_block_read();
        regs->rip -= INT80_LENGTH;
        return schedule((uint64_t)regs);
    }

    if (n > 0)
        file->offset += n;
    regs->rax = n;
    return (uint64_t)regs;
}

static uint64_t sys_write(struct interrupt_frame *regs) {
    struct file *file = process_file((int)regs->rdi);
    const char *buf = (const char *)regs->rsi;
    uint64_t len = regs->rdx < IO_MAX ? regs->rdx : IO_MAX;

    if (file == NULL || !vmm_user_ok(regs->rsi, len, false)) {
        regs->rax = file == NULL ? -EBADF : -EFAULT;
        return (uint64_t)regs;
    }

    int64_t n = vfs_write(file->node, file->offset, buf, len);
    if (n > 0)
        file->offset += n;
    regs->rax = n;
    return (uint64_t)regs;
}

// the offset of a dir fd is the index of the next entry
static uint64_t sys_readdir(struct interrupt_frame *regs) {
    struct file *file = process_file((int)regs->rdi);
    char *buf = (char *)regs->rsi;
    uint64_t len = regs->rdx;

    int64_t err = 0;
    if (file == NULL)
        err = -EBADF;
    else if (file->node->type != VFS_DIR)
        err = -ENOTDIR;
    else if (len == 0 || len > IO_MAX)
        err = -EINVAL;
    else if (!vmm_user_ok(regs->rsi, len, true))
        err = -EFAULT;

    if (err != 0) {
        regs->rax = err;
        return (uint64_t)regs;
    }

    struct vnode *child = vfs_child(file->node, file->offset);
    if (child == NULL) {
        regs->rax = 0;
        return (uint64_t)regs;
    }

    uint64_t n = 0;
    for (; n < len - 1 && child->name[n] != '\0'; n++)
        buf[n] = child->name[n];
    buf[n] = '\0';

    file->offset++;
    regs->rax = n;
    return (uint64_t)regs;
}

static int64_t sys_lseek(int fd, int64_t offset, int whence) {
    struct file *file = process_file(fd);
    if (file == NULL)
        return -EBADF;
    if (file->node->tty)
        return -ESPIPE;

    int64_t base;
    if (whence == SEEK_SET)
        base = 0;
    else if (whence == SEEK_CUR)
        base = file->offset;
    else if (whence == SEEK_END)
        base = file->node->size;
    else
        return -EINVAL;

    if ((offset < 0 && base + offset < 0) || (offset > 0 && base > INT64_MAX - offset))
        return -EINVAL;

    file->offset = base + offset;
    return file->offset;
}

// only tcgets for isatty and the termios content is not filled yet
static int64_t sys_ioctl(int fd, uint64_t request) {
    struct file *file = process_file(fd);
    if (file == NULL)
        return -EBADF;
    if (request != TCGETS || !file->node->tty)
        return -ENOTTY;
    return 0;
}

struct timespec {
    int64_t sec;
    int64_t nsec;
};

static int64_t sys_clock_gettime(int clock, uint64_t user_ts) {
    if (!vmm_user_ok(user_ts, sizeof(struct timespec), true))
        return -EFAULT;

    struct timespec ts;
    uint64_t ms = timer_get_ticks() * MS_PER_TICK;

    if (clock == CLOCK_MONOTONIC) {
        ts.sec = ms / 1000;
        ts.nsec = (ms % 1000) * 1000000;
    } else if (clock == CLOCK_REALTIME) {
        ts.sec = rtc_unix_time();
        ts.nsec = 0;
    } else {
        return -EINVAL;
    }

    memcpy((void *)user_ts, &ts, sizeof(ts));
    return 0;
}

// one thread per process for now so wait only yields and wake has nobody to wake
static int64_t sys_futex(uint64_t addr, int op, int value) {
    if ((addr & 3) || !vmm_user_ok(addr, sizeof(int), false))
        return -EFAULT;

    op &= ~FUTEX_PRIVATE_FLAG;
    if (op == FUTEX_WAIT)
        return *(volatile int *)addr != value ? -EAGAIN : 0;
    if (op == FUTEX_WAKE)
        return 0;
    return -ENOSYS;
}

uint64_t syscall_handler(struct interrupt_frame *regs) {
    if (regs->rax == SYS_READ) {
        return sys_read(regs);
    } else if (regs->rax == SYS_WRITE) {
        return sys_write(regs);
    } else if (regs->rax == SYS_OPEN) {
        char path[VFS_PATH_MAX];
        regs->rax = copy_user_string(regs->rdi, path, sizeof(path)) ? process_open(path) : -EFAULT;
    } else if (regs->rax == SYS_CLOSE) {
        regs->rax = process_close((int)regs->rdi);
    } else if (regs->rax == SYS_MMAP) {
        // the address is only a hint so it is ignored
        uint64_t flags = regs->r10;
        bool anon_private = (flags & (MAP_PRIVATE | MAP_ANONYMOUS)) == (MAP_PRIVATE | MAP_ANONYMOUS);
        regs->rax = anon_private && !(flags & MAP_FIXED) ? process_mmap(regs->rsi, (int)regs->rdx) : -EINVAL;
    } else if (regs->rax == SYS_MUNMAP) {
        regs->rax = process_munmap(regs->rdi, regs->rsi);
    } else if (regs->rax == SYS_ARCH_PRCTL) {
        regs->rax = regs->rdi == ARCH_SET_FS ? process_set_fs(regs->rsi) : -EINVAL;
    } else if (regs->rax == SYS_LSEEK) {
        regs->rax = sys_lseek((int)regs->rdi, (int64_t)regs->rsi, (int)regs->rdx);
    } else if (regs->rax == SYS_IOCTL) {
        regs->rax = sys_ioctl((int)regs->rdi, regs->rsi);
    } else if (regs->rax == SYS_CLOCK_GETTIME) {
        regs->rax = sys_clock_gettime((int)regs->rdi, regs->rsi);
    } else if (regs->rax == SYS_FUTEX) {
        int64_t r = sys_futex(regs->rdi, (int)regs->rsi, (int)regs->rdx);
        regs->rax = r;
        // a wait that would sleep gives the cpu away instead
        if (r == 0 && ((int)regs->rsi & ~FUTEX_PRIVATE_FLAG) == FUTEX_WAIT)
            return schedule((uint64_t)regs);
    } else if (regs->rax == SYS_CHDIR) {
        char path[VFS_PATH_MAX];
        regs->rax = copy_user_string(regs->rdi, path, sizeof(path)) ? process_chdir(path) : -EFAULT;
    } else if (regs->rax == SYS_GETCWD) {
        const char *dir = process_cwd();
        uint64_t len = strlen(dir);

        if (regs->rsi <= len || !vmm_user_ok(regs->rdi, len + 1, true)) {
            regs->rax = regs->rsi <= len ? -ERANGE : -EFAULT;
            return (uint64_t)regs;
        }

        memcpy((char *)regs->rdi, dir, len + 1);
        regs->rax = len;
    } else if (regs->rax == SYS_READDIR) {
        return sys_readdir(regs);
    } else if (regs->rax == SYS_YIELD) {
        regs->rax = 0;
        return schedule((uint64_t)regs);
    } else if (regs->rax == SYS_EXIT) {
        process_exit((int)regs->rdi);
        return schedule((uint64_t)regs);
    } else if (regs->rax == SYS_SLEEP) {
        process_sleep(regs->rdi);
        regs->rax = 0;
        return schedule((uint64_t)regs);
    } else if (regs->rax == SYS_SPAWN) {
        char line[ARGS_MAX];
        regs->rax = copy_user_string(regs->rdi, line, sizeof(line)) ? process_spawn(line) : -EFAULT;
    } else if (regs->rax == SYS_WAIT) {
        if (regs->rsi != 0 && !vmm_user_ok(regs->rsi, sizeof(int), true)) {
            regs->rax = -EFAULT;
            return (uint64_t)regs;
        }

        int exit_code;
        int result = process_wait((int)regs->rdi, &exit_code);

        if (result == 0) {
            regs->rip -= INT80_LENGTH;
            return schedule((uint64_t)regs);
        }

        if (result > 0 && regs->rsi != 0)
            *(int *)regs->rsi = exit_code;
        regs->rax = result > 0 ? regs->rdi : (uint64_t)result;
    } else {
        regs->rax = -ENOSYS;
    }
    return (uint64_t)regs;
}
