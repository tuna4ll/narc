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
#include "pmm.h"
#include "pipe.h"
#include "kernel.h"
#include "kprint.h"

#define SYS_READ    0
#define SYS_WRITE   1
#define SYS_OPEN    2
#define SYS_CLOSE   3
#define SYS_STAT    4
#define SYS_FSTAT   5
#define SYS_LSTAT   6
#define SYS_POLL    7
#define SYS_LSEEK   8
#define SYS_MMAP    9
#define SYS_MUNMAP  11
#define SYS_RT_SIGACTION 13
#define SYS_RT_SIGPROCMASK 14
#define SYS_RT_SIGRETURN 15
#define SYS_IOCTL   16
#define SYS_PIPE    22
#define SYS_YIELD   24
#define SYS_DUP     32
#define SYS_DUP2    33
#define SYS_NANOSLEEP 35
#define SYS_GETPID  39
#define SYS_FORK    57
#define SYS_VFORK   58
#define SYS_EXECVE  59
#define SYS_EXIT    60
#define SYS_WAIT4   61
#define SYS_KILL    62
#define SYS_UNAME   63
#define SYS_FCNTL   72
#define SYS_GETCWD  79
#define SYS_CHDIR   80
#define SYS_GETUID  102
#define SYS_GETGID  104
#define SYS_GETEUID 107
#define SYS_GETEGID 108
#define SYS_SETPGID 109
#define SYS_GETPPID 110
#define SYS_GETPGRP 111
#define SYS_SETSID  112
#define SYS_GETPGID 121
#define SYS_GETSID  124
#define SYS_ARCH_PRCTL 158
#define SYS_TKILL   200
#define SYS_FUTEX   202
#define SYS_GETDENTS64 217
#define SYS_CLOCK_GETTIME 228
#define SYS_EXIT_GROUP 231
#define SYS_TGKILL  234
#define SYS_DUP3    292
#define SYS_PIPE2   293

#define IO_MAX 4096

#define MAP_PRIVATE   0x02
#define MAP_FIXED     0x10
#define MAP_ANONYMOUS 0x20

#define ARCH_SET_FS 0x1002

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

#define O_WRONLY    1
#define O_NONBLOCK  04000
#define O_APPEND    02000
#define O_DIRECTORY 0200000
#define O_CLOEXEC   02000000

#define F_DUPFD 0
#define F_GETFD 1
#define F_SETFD 2
#define F_GETFL 3
#define F_SETFL 4
#define F_DUPFD_CLOEXEC 1030

#define S_IFIFO 0010000
#define S_IFCHR 0020000
#define S_IFDIR 0040000
#define S_IFREG 0100000

#define DT_FIFO 1
#define DT_CHR 2
#define DT_DIR 4
#define DT_REG 8


#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_PRIVATE_FLAG 128

#define RUSAGE_SIZE 144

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

    if (n == VFS_RESTART || (n == VFS_AGAIN && !(file->flags & O_NONBLOCK))) {
        return process_retry(regs);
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

    if (n == VFS_RESTART || (n == VFS_AGAIN && !(file->flags & O_NONBLOCK))) {
        return process_retry(regs);
    }
    if (n == -EPIPE)
        process_signal(process_current(), SIGPIPE);

    if (n > 0)
        file->offset += n;
    regs->rax = n;
    return (uint64_t)regs;
}

struct pollfd {
    int fd;
    short events;
    short revents;
};

#define POLL_MAX MAX_FILES

static uint64_t sys_poll(struct interrupt_frame *regs) {
    struct pollfd *fds = (struct pollfd *)regs->rdi;
    uint64_t count = regs->rsi;
    int timeout = (int)regs->rdx;

    if (count > POLL_MAX || !vmm_user_ok(regs->rdi, count * sizeof(struct pollfd), true)) {
        regs->rax = count > POLL_MAX ? -EINVAL : -EFAULT;
        return (uint64_t)regs;
    }

    int ready = 0;
    for (uint64_t i = 0; i < count; i++) {
        fds[i].revents = 0;
        if (fds[i].fd < 0)
            continue;
        struct file *file = process_file(fds[i].fd);
        if (file == NULL) {
            fds[i].revents = POLLNVAL;
        } else {
            int events = file->node->ops->poll ? file->node->ops->poll(file->node) : POLLIN | POLLOUT;
            fds[i].revents = events & (fds[i].events | POLLERR | POLLHUP);
        }
        if (fds[i].revents != 0)
            ready++;
    }

    if (ready == 0 && timeout != 0 && !(timeout > 0 && process_poll_expired(timeout))) {
        return process_retry(regs);
    }

    process_poll_done();
    regs->rax = ready;
    return (uint64_t)regs;
}

static int64_t sys_lseek(int fd, int64_t offset, int whence) {
    struct file *file = process_file(fd);
    if (file == NULL)
        return -EBADF;
    if (file->node->tty || file->node->fifo)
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

static int64_t sys_ioctl(int fd, uint64_t request, uint64_t arg) {
    struct file *file = process_file(fd);
    if (file == NULL)
        return -EBADF;
    if (file->node->ops->ioctl == NULL)
        return -ENOTTY;
    return file->node->ops->ioctl(file->node, request, arg);
}

static int64_t sys_open(uint64_t user_path, uint64_t flags) {
    char path[VFS_PATH_MAX];
    if (!copy_user_string(user_path, path, sizeof(path)))
        return -EFAULT;

    int fd = process_open(path, flags);
    if (fd >= 0 && (flags & O_DIRECTORY) && process_file(fd)->node->type != VFS_DIR) {
        process_close(fd);
        return -ENOTDIR;
    }
    return fd;
}

struct timespec {
    int64_t sec;
    int64_t nsec;
};

struct stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t pad0;
    uint64_t st_rdev;
    int64_t st_size;
    int64_t st_blksize;
    int64_t st_blocks;
    struct timespec st_atime;
    struct timespec st_mtime;
    struct timespec st_ctime;
    int64_t reserved[3];
};

// nodes never move so the address works as an inode number
static uint64_t inode_of(struct vnode *node) {
    return (uint64_t)node >> 4;
}

static int64_t fill_stat(struct vnode *node, uint64_t user_stat) {
    if (!vmm_user_ok(user_stat, sizeof(struct stat), true))
        return -EFAULT;

    struct stat st;
    memset(&st, 0, sizeof(st));
    st.st_ino = inode_of(node);
    st.st_nlink = node->type == VFS_DIR ? 2 : 1;
    st.st_size = node->size;
    st.st_blksize = PAGE_SIZE;
    st.st_blocks = (node->size + 511) / 512;

    if (node->type == VFS_DIR) {
        st.st_mode = S_IFDIR | 0755;
    } else if (node->rdev != 0) {
        st.st_mode = S_IFCHR | (node->tty ? 0620 : 0666);
        st.st_rdev = node->rdev;
    } else if (node->fifo) {
        st.st_mode = S_IFIFO | 0600;
    } else {
        st.st_mode = S_IFREG | 0755;
    }

    memcpy((void *)user_stat, &st, sizeof(st));
    return 0;
}

// there are no symlinks so lstat is the same as stat
static int64_t sys_stat(uint64_t user_path, uint64_t user_stat) {
    char path[VFS_PATH_MAX];
    if (!copy_user_string(user_path, path, sizeof(path)))
        return -EFAULT;

    struct vnode *node;
    int err = process_resolve(path, &node);
    return err < 0 ? err : fill_stat(node, user_stat);
}

static int64_t sys_fstat(int fd, uint64_t user_stat) {
    struct file *file = process_file(fd);
    return file != NULL ? fill_stat(file->node, user_stat) : -EBADF;
}

struct dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    uint16_t d_reclen;
    uint8_t d_type;
    char d_name[];
} __attribute__((packed));

static uint8_t dirent_type(struct vnode *node) {
    if (node->type == VFS_DIR)
        return DT_DIR;
    if (node->fifo)
        return DT_FIFO;
    return node->rdev != 0 ? DT_CHR : DT_REG;
}

// the offset of a dir fd is the index of the next entry and the first two are dot and dotdot
static int64_t sys_getdents64(int fd, uint64_t user_buf, uint64_t len) {
    struct file *file = process_file(fd);
    if (file == NULL)
        return -EBADF;
    if (file->node->type != VFS_DIR)
        return -ENOTDIR;
    if (!vmm_user_ok(user_buf, len, true))
        return -EFAULT;

    uint64_t used = 0;
    for (;;) {
        struct vnode *dir = file->node;
        struct vnode *node;
        const char *name;

        if (file->offset == 0) {
            node = dir;
            name = ".";
        } else if (file->offset == 1) {
            node = dir->parent != NULL ? dir->parent : dir;
            name = "..";
        } else {
            node = vfs_child(dir, file->offset - 2);
            if (node == NULL)
                break;
            name = node->name;
        }

        uint64_t name_len = strlen(name);
        uint64_t reclen = (sizeof(struct dirent64) + name_len + 1 + 7) & ~7ull;
        if (used + reclen > len) {
            if (used == 0)
                return -EINVAL;
            break;
        }

        struct dirent64 *d = (struct dirent64 *)(user_buf + used);
        d->d_ino = inode_of(node);
        d->d_off = file->offset + 1;
        d->d_reclen = reclen;
        d->d_type = dirent_type(node);
        memcpy(d->d_name, name, name_len + 1);

        used += reclen;
        file->offset++;
    }
    return used;
}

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

static int64_t sys_pipe2(uint64_t user_fds, int flags) {
    if (!vmm_user_ok(user_fds, 2 * sizeof(int), true))
        return -EFAULT;
    if (flags & ~(O_CLOEXEC | O_NONBLOCK))
        return -EINVAL;

    struct vnode *read_end, *write_end;
    if (!pipe_create(&read_end, &write_end))
        return -ENOMEM;

    int fds[2];
    fds[0] = process_install(read_end, flags, 0);
    fds[1] = fds[0] < 0 ? fds[0] : process_install(write_end, flags | O_WRONLY, 0);

    if (fds[1] < 0) {
        if (fds[0] >= 0)
            process_close(fds[0]);
        else
            read_end->ops->release(read_end);
        write_end->ops->release(write_end);
        return fds[1];
    }

    memcpy((void *)user_fds, fds, sizeof(fds));
    return 0;
}

static int64_t sys_fcntl(int fd, int cmd, uint64_t arg) {
    struct file *file = process_file(fd);
    if (file == NULL)
        return -EBADF;

    switch (cmd) {
    case F_DUPFD:
    case F_DUPFD_CLOEXEC: {
        int newfd = process_dup(fd, -1, (int)arg);
        if (newfd >= 0 && cmd == F_DUPFD_CLOEXEC)
            process_set_fd_flags(newfd, FD_CLOEXEC);
        return newfd;
    }
    case F_GETFD:
        return process_get_fd_flags(fd);
    case F_SETFD:
        return process_set_fd_flags(fd, (int)arg);
    case F_GETFL:
        return file->flags;
    case F_SETFL:
        file->flags = (file->flags & ~(O_NONBLOCK | O_APPEND)) | ((int)arg & (O_NONBLOCK | O_APPEND));
        return 0;
    }
    return -EINVAL;
}

static int64_t sys_dup3(int fd, int newfd, int flags) {
    if (fd == newfd || (flags & ~O_CLOEXEC))
        return -EINVAL;
    if (newfd < 0)
        return -EBADF;

    int r = process_dup(fd, newfd, 0);
    if (r >= 0 && (flags & O_CLOEXEC))
        process_set_fd_flags(r, FD_CLOEXEC);
    return r;
}

static int64_t sys_execve(struct interrupt_frame *regs) {
    char path[VFS_PATH_MAX];
    if (!copy_user_string(regs->rdi, path, sizeof(path)))
        return -EFAULT;
    return process_execve(path, regs->rsi, regs->rdx, regs);
}

static uint64_t sys_wait4(struct interrupt_frame *regs) {
    uint64_t user_status = regs->rsi;
    uint64_t user_rusage = regs->r10;
    if ((user_status != 0 && !vmm_user_ok(user_status, sizeof(int), true))
        || (user_rusage != 0 && !vmm_user_ok(user_rusage, RUSAGE_SIZE, true))) {
        regs->rax = -EFAULT;
        return (uint64_t)regs;
    }

    int status = 0;
    int options = (int)regs->rdx;
    int pid = process_wait((int)regs->rdi, &status, options);

    if (pid == 0 && !(options & WNOHANG)) {
        process_mark_blocked(BLOCKED_RETRY);
        regs->rip -= INT80_LENGTH;
        return schedule((uint64_t)regs);
    }

    if (pid > 0 && user_status != 0)
        *(int *)user_status = status;
    if (pid > 0 && user_rusage != 0)
        memset((void *)user_rusage, 0, RUSAGE_SIZE);
    regs->rax = pid;
    return (uint64_t)regs;
}

#define UTS_LEN 65

static int64_t sys_uname(uint64_t user_buf) {
    static const char fields[6][UTS_LEN] = { "narc", "narc", NARC_RELEASE, "#1", "x86_64", "(none)" };
    if (!vmm_user_ok(user_buf, sizeof(fields), true))
        return -EFAULT;
    memcpy((void *)user_buf, fields, sizeof(fields));
    return 0;
}

static int64_t sys_nanosleep(uint64_t user_ts) {
    if (!vmm_user_ok(user_ts, sizeof(struct timespec), false))
        return -EFAULT;

    struct timespec ts;
    memcpy(&ts, (const void *)user_ts, sizeof(ts));
    if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= 1000000000)
        return -EINVAL;

    process_sleep(ts.sec * 1000 + ts.nsec / 1000000);
    process_mark_blocked(BLOCKED_SLEEP);
    return 0;
}

uint64_t syscall_handler(struct interrupt_frame *regs) {
    if (regs->rax == SYS_READ) {
        return sys_read(regs);
    } else if (regs->rax == SYS_WRITE) {
        return sys_write(regs);
    } else if (regs->rax == SYS_POLL) {
        return sys_poll(regs);
    } else if (regs->rax == SYS_OPEN) {
        regs->rax = sys_open(regs->rdi, regs->rsi);
    } else if (regs->rax == SYS_STAT || regs->rax == SYS_LSTAT) {
        regs->rax = sys_stat(regs->rdi, regs->rsi);
    } else if (regs->rax == SYS_FSTAT) {
        regs->rax = sys_fstat((int)regs->rdi, regs->rsi);
    } else if (regs->rax == SYS_GETDENTS64) {
        regs->rax = sys_getdents64((int)regs->rdi, regs->rsi, regs->rdx);
    } else if (regs->rax == SYS_DUP) {
        regs->rax = process_dup((int)regs->rdi, -1, 0);
    } else if (regs->rax == SYS_DUP2) {
        regs->rax = process_dup((int)regs->rdi, (int)regs->rsi, 0);
    } else if (regs->rax == SYS_DUP3) {
        regs->rax = sys_dup3((int)regs->rdi, (int)regs->rsi, (int)regs->rdx);
    } else if (regs->rax == SYS_PIPE || regs->rax == SYS_PIPE2) {
        regs->rax = sys_pipe2(regs->rdi, regs->rax == SYS_PIPE ? 0 : (int)regs->rsi);
    } else if (regs->rax == SYS_FCNTL) {
        regs->rax = sys_fcntl((int)regs->rdi, (int)regs->rsi, regs->rdx);
    } else if (regs->rax == SYS_FORK || regs->rax == SYS_VFORK) {
        regs->rax = process_fork(regs);
    } else if (regs->rax == SYS_EXECVE) {
        int64_t r = sys_execve(regs);
        if (r < 0)
            regs->rax = r;
    } else if (regs->rax == SYS_GETPID) {
        regs->rax = process_getpid();
    } else if (regs->rax == SYS_GETPPID) {
        regs->rax = process_getppid();
    } else if (regs->rax == SYS_SETPGID) {
        regs->rax = process_setpgid((int)regs->rdi, (int)regs->rsi);
    } else if (regs->rax == SYS_GETPGID || regs->rax == SYS_GETPGRP) {
        regs->rax = process_getpgid(regs->rax == SYS_GETPGRP ? 0 : (int)regs->rdi);
    } else if (regs->rax == SYS_SETSID) {
        regs->rax = process_setsid();
    } else if (regs->rax == SYS_GETSID) {
        regs->rax = process_getsid((int)regs->rdi);
    } else if (regs->rax == SYS_GETUID || regs->rax == SYS_GETGID || regs->rax == SYS_GETEUID || regs->rax == SYS_GETEGID) {
        regs->rax = 0;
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
        int64_t r = sys_ioctl((int)regs->rdi, regs->rsi, regs->rdx);
        if (r == VFS_RESTART)
            return process_retry(regs);
        regs->rax = r;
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
    } else if (regs->rax == SYS_YIELD) {
        regs->rax = 0;
        return schedule((uint64_t)regs);
    } else if (regs->rax == SYS_EXIT || regs->rax == SYS_EXIT_GROUP) {
        process_exit(EXIT_STATUS((int)regs->rdi));
        return schedule((uint64_t)regs);
    } else if (regs->rax == SYS_NANOSLEEP) {
        int64_t r = sys_nanosleep(regs->rdi);
        regs->rax = r;
        if (r == 0)
            return schedule((uint64_t)regs);
    } else if (regs->rax == SYS_WAIT4) {
        return sys_wait4(regs);
    } else if (regs->rax == SYS_RT_SIGACTION) {
        regs->rax = signal_action((int)regs->rdi, regs->rsi, regs->rdx, regs->r10);
    } else if (regs->rax == SYS_RT_SIGPROCMASK) {
        regs->rax = signal_procmask((int)regs->rdi, regs->rsi, regs->rdx, regs->r10);
    } else if (regs->rax == SYS_RT_SIGRETURN) {
        return signal_return(regs);
    } else if (regs->rax == SYS_UNAME) {
        regs->rax = sys_uname(regs->rdi);
    } else if (regs->rax == SYS_KILL) {
        regs->rax = process_kill_pid((int)regs->rdi, (int)regs->rsi);
    } else if (regs->rax == SYS_TKILL || regs->rax == SYS_TGKILL) {
        int tid = (int)(regs->rax == SYS_TKILL ? regs->rdi : regs->rsi);
        int sig = (int)(regs->rax == SYS_TKILL ? regs->rsi : regs->rdx);
        regs->rax = tid > 0 ? process_kill_pid(tid, sig) : -EINVAL;
    } else {
        struct process *p = process_current();
        kprint("syscall: %lu not implemented (pid %d %s)\n", regs->rax, p->pid, p->name);
        regs->rax = -ENOSYS;
    }
    return (uint64_t)regs;
}
