#include <stdbool.h>
#include <stdint.h>

#include "process.h"
#include "vmm.h"
#include "mem.h"
#include "errno.h"

#define SIGURG  23
#define SIGWINCH 28

#define SA_SIGINFO   0x00000004
#define SA_RESTART   0x10000000
#define SA_NODEFER   0x40000000
#define SA_RESETHAND 0x80000000

#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

#define RED_ZONE 128
#define SIGINFO_SIZE 128
#define USER_RFLAGS 0xCD5
#define MXCSR_OFFSET 24
#define MXCSR_VALID 0xFFBF

#define UNBLOCKABLE (SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP))

struct sigframe {
    uint8_t fpu[FPU_STATE_SIZE];
    struct interrupt_frame regs;
    uint64_t mask;
    int32_t info[SIGINFO_SIZE / 4];
};

static bool ignored_by_default(int sig) {
    return sig == SIGCHLD || sig == SIGCONT || sig == SIGURG || sig == SIGWINCH;
}

bool signal_ignored(struct process *p, int sig) {
    uint64_t handler = p->actions[sig].handler;
    if (sig == SIGKILL)
        return false;
    // init only gets the signals it asked for like on linux
    if (handler == SIG_DFL)
        return ignored_by_default(sig) || p->pid == 1;
    return handler == SIG_IGN;
}

int64_t signal_action(int sig, uint64_t user_act, uint64_t user_old, uint64_t size) {
    if (sig < 1 || sig >= NSIG || size != sizeof(uint64_t))
        return -EINVAL;
    if (user_act != 0 && (sig == SIGKILL || sig == SIGSTOP))
        return -EINVAL;
    if ((user_act != 0 && !vmm_user_ok(user_act, sizeof(struct sigaction), false))
        || (user_old != 0 && !vmm_user_ok(user_old, sizeof(struct sigaction), true)))
        return -EFAULT;

    struct process *p = process_current();
    struct sigaction old = p->actions[sig];
    if (user_act != 0) {
        memcpy(&p->actions[sig], (const void *)user_act, sizeof(struct sigaction));
        p->actions[sig].mask &= ~UNBLOCKABLE;
        if (signal_ignored(p, sig))
            p->sig_pending &= ~SIG_BIT(sig);
    }
    if (user_old != 0)
        memcpy((void *)user_old, &old, sizeof(old));
    return 0;
}

int64_t signal_procmask(int how, uint64_t user_set, uint64_t user_old, uint64_t size) {
    if (size != sizeof(uint64_t))
        return -EINVAL;
    if ((user_set != 0 && !vmm_user_ok(user_set, sizeof(uint64_t), false))
        || (user_old != 0 && !vmm_user_ok(user_old, sizeof(uint64_t), true)))
        return -EFAULT;

    struct process *p = process_current();
    uint64_t old = p->sig_mask;
    if (user_set != 0) {
        uint64_t set = *(const uint64_t *)user_set;
        if (how == SIG_BLOCK)
            p->sig_mask |= set;
        else if (how == SIG_UNBLOCK)
            p->sig_mask &= ~set;
        else if (how == SIG_SETMASK)
            p->sig_mask = set;
        else
            return -EINVAL;
        p->sig_mask &= ~UNBLOCKABLE;
    }
    if (user_old != 0)
        *(uint64_t *)user_old = old;
    return 0;
}

void signal_reset_on_exec(struct process *p) {
    for (int sig = 1; sig < NSIG; sig++) {
        bool ignore = p->actions[sig].handler == SIG_IGN;
        p->actions[sig] = (struct sigaction){ .handler = ignore ? SIG_IGN : SIG_DFL };
    }
}

static void interrupt_syscall(struct process *p, struct interrupt_frame *f, bool restart) {
    if (p->blocked_in == BLOCKED_RETRY && !restart) {
        f->rip += 2;
        f->rax = -EINTR;
    } else if (p->blocked_in == BLOCKED_SLEEP) {
        f->rax = -EINTR;
    }
    p->blocked_in = BLOCKED_NONE;
    p->poll_deadline = 0;
}

static bool push_frame(struct process *p, struct interrupt_frame *f, int sig) {
    struct sigaction *act = &p->actions[sig];

    uint64_t sp = ((f->rsp - RED_ZONE - sizeof(struct sigframe)) & ~15ull) - sizeof(uint64_t);
    if (f->rsp < RED_ZONE + sizeof(struct sigframe) + 32
        || !vmm_user_ok(sp, sizeof(uint64_t) + sizeof(struct sigframe), true))
        return false;

    interrupt_syscall(p, f, act->flags & SA_RESTART);

    struct sigframe *frame = (struct sigframe *)(sp + sizeof(uint64_t));
    // the kernel is built without sse so these are still the user registers
    __asm__ volatile ("fxsave %0" : "=m"(frame->fpu));
    frame->regs = *f;
    frame->mask = p->sig_mask;
    memset(frame->info, 0, sizeof(frame->info));
    frame->info[0] = sig;
    *(uint64_t *)sp = act->restorer;

    p->sig_mask |= act->mask;
    if (!(act->flags & SA_NODEFER))
        p->sig_mask |= SIG_BIT(sig);
    p->sig_mask &= ~UNBLOCKABLE;

    uint64_t handler = act->handler;
    if (act->flags & SA_RESETHAND)
        *act = (struct sigaction){ .handler = SIG_DFL };

    f->rip = handler;
    f->rsp = sp;
    f->rdi = sig;
    f->rsi = (uint64_t)frame->info;
    // shortcut: the third argument is the saved frame and not a real ucontext fill one when a program reads it
    f->rdx = (uint64_t)&frame->regs;
    f->rax = 0;
    f->rflags &= ~0x400ull;
    return true;
}

static int next_signal(struct process *p) {
    uint64_t ready = p->sig_pending & (~p->sig_mask | UNBLOCKABLE);
    return ready != 0 ? __builtin_ctzll(ready) + 1 : 0;
}

bool signal_waiting(struct process *p) {
    return next_signal(p) != 0;
}

uint64_t signal_deliver(uint64_t rsp) {
    for (;;) {
        struct process *p = process_current();
        struct interrupt_frame *f = (struct interrupt_frame *)rsp;
        if (p == NULL || p->pid == 0 || (f->cs & 3) != 3 || p->state != PROC_RUNNING)
            return rsp;

        int sig = next_signal(p);
        if (sig == 0) {
            if (p->blocked_in == BLOCKED_SLEEP && process_sleep_again()) {
                rsp = schedule(rsp);
                continue;
            }
            p->blocked_in = BLOCKED_NONE;
            return rsp;
        }
        p->sig_pending &= ~SIG_BIT(sig);

        if (signal_ignored(p, sig))
            continue;

        if (p->actions[sig].handler == SIG_DFL && (SIG_BIT(sig) & STOP_SIGNALS)) {
            // only sigstop stops a group nobody is left to continue
            if (sig != SIGSTOP && process_group_orphaned(p->pgid))
                continue;
            process_stop(sig);
            rsp = schedule(rsp);
            continue;
        }

        if (p->actions[sig].handler == SIG_DFL) {
            process_exit(sig);
            rsp = schedule(rsp);
            continue;
        }

        if (!push_frame(p, f, sig)) {
            process_exit(11);
            rsp = schedule(rsp);
            continue;
        }
        p->blocked_in = BLOCKED_NONE;
        return rsp;
    }
}

uint64_t signal_return(struct interrupt_frame *regs) {
    struct process *p = process_current();
    uint64_t addr = regs->rsp;

    static struct sigframe frame __attribute__((aligned(16)));
    if ((addr & 15) || !vmm_user_ok(addr, sizeof(frame), false)) {
        process_exit(11);
        return schedule((uint64_t)regs);
    }
    memcpy(&frame, (const void *)addr, sizeof(frame));

    // anything that would fault the kernel on iretq or fxrstor is cleaned first
    if (frame.regs.rip >= USER_SPACE_END || frame.regs.rsp >= USER_SPACE_END) {
        process_exit(11);
        return schedule((uint64_t)regs);
    }
    *(uint32_t *)(frame.fpu + MXCSR_OFFSET) &= MXCSR_VALID;
    __asm__ volatile ("fxrstor %0" : : "m"(frame.fpu));

    uint64_t rflags = regs->rflags;
    *regs = frame.regs;
    regs->cs = 0x23;
    regs->ss = 0x1B;
    regs->rflags = (rflags & ~(uint64_t)USER_RFLAGS) | (frame.regs.rflags & USER_RFLAGS) | 0x200;
    p->sig_mask = frame.mask & ~UNBLOCKABLE;
    p->blocked_in = BLOCKED_NONE;
    return (uint64_t)regs;
}
