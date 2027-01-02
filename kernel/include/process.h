#ifndef PROCESS_H
#define PROCESS_H

#include <stdbool.h>
#include <stdint.h>

#include "vfs.h"
#include "cpu.h"
#include "idt.h"

#define MAX_PROCESSES 32

#define USER_CODE_ADDR   0x400000
// stack sits at the top of the lower half away from the image and mmap
#define USER_STACK_TOP   0x7FFFFFFFF000ull
#define USER_STACK_PAGES 64
#define USER_MMAP_BASE   0x100000000000ull
#define USER_MMAP_END    0x7F0000000000ull
#define KERNEL_STACK_SIZE 16384
#define QUANTUM_TICKS 5

#define PROC_UNUSED  0
#define PROC_READY   1
#define PROC_RUNNING 2
#define PROC_DEAD    3
#define PROC_SLEEPING 4
#define PROC_WAITING 5
#define PROC_ZOMBIE  6
#define PROC_READING 7
#define PROC_STOPPED 8

#define PROC_NAME_LEN 32
#define MAX_FILES 64

#define FD_CLOEXEC 1

// linux wait status for a normal exit and a signal is just its number
#define EXIT_STATUS(code) (((code) & 0xFF) << 8)
#define STOP_STATUS(sig) ((sig) << 8 | 0x7F)
#define CONTINUE_STATUS 0xFFFF

#define SIGHUP  1
#define SIGINT  2
#define SIGQUIT 3
#define SIGKILL 9
#define SIGPIPE 13
#define SIGCHLD 17
#define SIGCONT 18
#define SIGSTOP 19
#define SIGTSTP 20
#define SIGTTIN 21
#define SIGTTOU 22
#define NSIG 65

#define SIG_BIT(sig) (1ull << ((sig) - 1))
#define STOP_SIGNALS (SIG_BIT(SIGSTOP) | SIG_BIT(SIGTSTP) | SIG_BIT(SIGTTIN) | SIG_BIT(SIGTTOU))

#define SA_NOCLDSTOP 1

#define WNOHANG    1
#define WUNTRACED  2
#define WCONTINUED 8

#define SIG_DFL 0
#define SIG_IGN 1

struct sigaction {
    uint64_t handler;
    uint64_t flags;
    uint64_t restorer;
    uint64_t mask;
};

struct file {
    struct vnode *node;
    uint64_t offset;
    int flags;
    int refs;
};

struct process {
    int pid;
    int state;
    char name[PROC_NAME_LEN];
    uint64_t pml4;
    uint8_t *kernel_stack;
    uint64_t rsp;
    struct process *parent;
    int status;
    int pgid;
    int sid;
    // wait status of a stop or continue the parent has not seen yet and zero for none
    int report;
    // the parent may not move a child to another group after exec
    bool execed;
    uint64_t wake_tick;
    // tick a timed poll gives up at and zero when no poll is waiting
    uint64_t poll_deadline;
    struct file *files[MAX_FILES];
    uint8_t fd_flags[MAX_FILES];
    char cwd[VFS_PATH_MAX];
    uint64_t mmap_next;
    uint64_t fs_base;
    struct sigaction actions[NSIG];
    uint64_t sig_mask;
    uint64_t sig_pending;
    int blocked_in;
    // fxsave needs 16 byte alignment
    uint8_t fpu[FPU_STATE_SIZE] __attribute__((aligned(16)));
};

struct process *process_create(const char *path, const uint8_t *image, uint64_t size);
int process_spawn(const char *path);
int64_t process_fork(struct interrupt_frame *regs);
int64_t process_execve(const char *path, uint64_t user_argv, uint64_t user_envp, struct interrupt_frame *regs);
int process_wait(int pid, int *status, int options);
void process_sleep(uint64_t ms);
bool process_poll_expired(uint64_t ms);
void process_poll_done(void);
void process_wake_readers(void);
// sleeps and runs the same syscall again after a wakeup
uint64_t process_retry(struct interrupt_frame *regs);
void process_exit(int status);
void process_stop(int sig);
bool process_sleep_again(void);
int process_signal_group(int pgid, int sig);
bool process_group_orphaned(int pgid);
bool process_group_in_session(int pgid, int sid);
int process_setpgid(int pid, int pgid);
int process_getpgid(int pid);
int process_getsid(int pid);
int process_setsid(void);
int process_kill_pid(int pid, int sig);
void process_signal(struct process *p, int sig);
struct process *process_current(void);

int process_open(const char *path, int flags);
int process_install(struct vnode *node, int flags, int min_fd);
struct file *process_file(int fd);
int process_resolve(const char *path, struct vnode **node);
int process_dup(int fd, int newfd, int min_fd);
int process_get_fd_flags(int fd);
int process_set_fd_flags(int fd, int flags);
int process_getpid(void);
int process_getppid(void);
int process_close(int fd);
int process_chdir(const char *path);
const char *process_cwd(void);
int64_t process_mmap(uint64_t len, int prot);
int64_t process_munmap(uint64_t addr, uint64_t len);
int64_t process_set_fs(uint64_t addr);

#define BLOCKED_NONE  0
#define BLOCKED_RETRY 1
#define BLOCKED_SLEEP 2

void process_mark_blocked(int kind);

uint64_t signal_deliver(uint64_t rsp);
int64_t signal_action(int sig, uint64_t user_act, uint64_t user_old, uint64_t size);
int64_t signal_procmask(int how, uint64_t user_set, uint64_t user_old, uint64_t size);
uint64_t signal_return(struct interrupt_frame *regs);
void signal_reset_on_exec(struct process *p);
bool signal_ignored(struct process *p, int sig);
bool signal_waiting(struct process *p);

__attribute__((noreturn))
void scheduler_start(void);
__attribute__((noreturn))
void scheduler_enter(void);
void scheduler_kick(void);
void process_free_dead(void);

uint64_t schedule(uint64_t rsp);
uint64_t scheduler_tick(uint64_t rsp);
uint64_t schedule_if_needed(uint64_t rsp);

#endif
