#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "process.h"
#include "vmm.h"
#include "pmm.h"
#include "mem.h"
#include "kprint.h"
#include "kernel.h"
#include "heap.h"
#include "tss.h"
#include "idt.h"
#include "vfs.h"
#include "tty.h"
#include "errno.h"
#include "cpu.h"
#include "smp.h"
#include "selftest.h"

#define KSTACK_REGION 0xFFFFB00000000000ull
#define KSTACK_PAGES (KERNEL_STACK_SIZE / PAGE_SIZE)

#define PT_LOAD 1
#define PF_X 1
#define PF_W 2
#define ET_EXEC 2
#define EM_X86_64 62
#define AT_NULL   0
#define AT_PHDR   3
#define AT_PHENT  4
#define AT_PHNUM  5
#define AT_PAGESZ 6
#define AT_ENTRY  9
#define PROT_WRITE 2
#define O_RDWR 2
#define O_CLOEXEC 02000000
#define PROT_EXEC 4
#define USER_IMAGE_END USER_MMAP_BASE

struct elf_header {
    uint8_t ident[16];
    uint16_t type;
    uint16_t machine;
    uint32_t version;
    uint64_t entry;
    uint64_t phoff;
    uint64_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct elf_segment {
    uint32_t type;
    uint32_t flags;
    uint64_t offset;
    uint64_t vaddr;
    uint64_t paddr;
    uint64_t filesz;
    uint64_t memsz;
    uint64_t align;
};

static struct process processes[MAX_PROCESSES];

struct cpu {
    struct process *running;
    struct process idle;
    uint64_t slice_used;
    bool kicked;
};

static struct cpu cpus[MAX_CPUS];
#define this_cpu (&cpus[cpu_id()])
#define current (this_cpu->running)

static int next_pid = 1;

static bool alive(struct process *p) {
    return p->state != PROC_UNUSED && p->state != PROC_DEAD && p->state != PROC_ZOMBIE;
}

static uint64_t map_new_page(uint64_t pml4, uint64_t virt, uint64_t flags) {
    uint64_t phys = pmm_alloc_page();
    if (phys == 0)
        return 0;

    memset(vmm_phys_to_virt(phys), 0, PAGE_SIZE);

    if (!vmm_map_page_in(pml4, virt, phys, flags | PTE_USER)) {
        pmm_free_page(phys);
        return 0;
    }
    return phys;
}

static bool load_segment(uint64_t pml4, const uint8_t *image, const struct elf_segment *s, uint64_t start, uint64_t end) {
    uint64_t flags = 0;
    if (s->flags & PF_W)
        flags |= PTE_WRITE;
    if (!(s->flags & PF_X))
        flags |= PTE_NX;

    uint64_t file_end = s->vaddr + s->filesz;

    for (uint64_t page = start; page < end; page += PAGE_SIZE) {
        uint64_t phys = map_new_page(pml4, page, flags);
        if (phys == 0)
            return false;

        uint64_t from = page < s->vaddr ? s->vaddr : page;
        uint64_t to = page + PAGE_SIZE < file_end ? page + PAGE_SIZE : file_end;
        if (from < to)
            memcpy((uint8_t *)vmm_phys_to_virt(phys) + (from - page), image + s->offset + (from - s->vaddr), to - from);
    }
    return true;
}

struct elf_info {
    uint64_t entry;
    uint64_t phdr;
    uint16_t phnum;
};

static bool load_elf(uint64_t pml4, const uint8_t *image, uint64_t size, struct elf_info *info) {
    if (size < sizeof(struct elf_header))
        return false;

    const struct elf_header *h = (const struct elf_header *)image;
    if (memcmp(h->ident, "\x7f" "ELF\x02\x01", 6) != 0
        || h->type != ET_EXEC
        || h->machine != EM_X86_64
        || h->phentsize != sizeof(struct elf_segment)
        || h->phoff > size
        || h->phnum * sizeof(struct elf_segment) > size - h->phoff) {
        return false;
    }

    const struct elf_segment *segments = (const struct elf_segment *)(image + h->phoff);
    uint64_t next_free = USER_CODE_ADDR;
    bool entry_ok = false;
    info->phdr = 0;

    for (uint16_t i = 0; i < h->phnum; i++) {
        const struct elf_segment *s = &segments[i];
        if (s->type != PT_LOAD || s->memsz == 0)
            continue;

        if (s->filesz > s->memsz
            || s->offset > size
            || s->filesz > size - s->offset
            || s->vaddr >= USER_IMAGE_END
            || s->memsz > USER_IMAGE_END - s->vaddr) {
            return false;
        }

        uint64_t start = s->vaddr & ~(uint64_t)(PAGE_SIZE - 1);
        uint64_t end = (s->vaddr + s->memsz + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
        if (start < next_free || !load_segment(pml4, image, s, start, end))
            return false;
        next_free = end;

        // the headers are only visible to userspace when a segment covers them
        if (h->phoff >= s->offset && h->phoff - s->offset < s->filesz)
            info->phdr = s->vaddr + (h->phoff - s->offset);

        if ((s->flags & PF_X) && h->entry >= s->vaddr && h->entry < s->vaddr + s->memsz)
            entry_ok = true;
    }

    info->entry = h->entry;
    info->phnum = h->phnum;
    return entry_ok;
}

static void kstack_free(uint8_t *stack) {
    for (uint64_t i = 0; i < KSTACK_PAGES; i++) {
        uint64_t phys = vmm_unmap_page((uint64_t)stack + i * PAGE_SIZE);
        if (phys != 0)
            pmm_free_page(phys);
    }
}

static uint8_t *kstack_alloc(int slot) {
    uint8_t *stack = (uint8_t *)(KSTACK_REGION + (slot * (KSTACK_PAGES + 1) + 1) * PAGE_SIZE);

    for (uint64_t i = 0; i < KSTACK_PAGES; i++) {
        uint64_t phys = pmm_alloc_page();
        if (phys == 0) {
            kstack_free(stack);
            return NULL;
        }
        if (!vmm_map_page((uint64_t)stack + i * PAGE_SIZE, phys, PTE_WRITE | PTE_NX)) {
            pmm_free_page(phys);
            kstack_free(stack);
            return NULL;
        }
    }
    return stack;
}

static struct process *free_slot(void) {
    for (int i = 0; i < MAX_PROCESSES; i++)
        if (processes[i].state == PROC_UNUSED)
            return &processes[i];
    return NULL;
}

// shortcut: arguments and environment share one page grow it when a program needs more
static uint64_t build_space(const uint8_t *image, uint64_t size, const char *args, uint64_t args_len,
                            int argc, int envc, uint64_t *entry, uint64_t *sp) {
    uint64_t auxv_words = 12;
    uint64_t words = 1 + (argc + 1) + (envc + 1) + auxv_words;
    if (args_len + words * sizeof(uint64_t) + 16 > PAGE_SIZE)
        return 0;

    uint64_t pml4 = vmm_new_address_space();
    if (pml4 == 0)
        return 0;

    struct elf_info elf;
    if (!load_elf(pml4, image, size, &elf)) {
        vmm_free_address_space(pml4);
        return 0;
    }

    uint64_t top_phys = 0;
    for (uint64_t i = 1; i <= USER_STACK_PAGES; i++) {
        uint64_t phys = map_new_page(pml4, USER_STACK_TOP - i * PAGE_SIZE, PTE_WRITE | PTE_NX);
        if (phys == 0) {
            vmm_free_address_space(pml4);
            return 0;
        }
        if (i == 1)
            top_phys = phys;
    }

    uint8_t *top = vmm_phys_to_virt(top_phys);
    uint64_t top_base = USER_STACK_TOP - PAGE_SIZE;
    uint64_t strings = USER_STACK_TOP - args_len;
    memcpy(top + (strings - top_base), args, args_len);

    uint64_t auxv[] = {
        AT_PHDR, elf.phdr, AT_PHENT, sizeof(struct elf_segment), AT_PHNUM, elf.phnum,
        AT_PAGESZ, PAGE_SIZE, AT_ENTRY, elf.entry, AT_NULL, 0,
    };
    // no phdr means a null pair here which still ends the list for a reader
    if (elf.phdr == 0)
        auxv[0] = auxv[1] = 0;

    *sp = (strings - words * sizeof(uint64_t)) & ~(uint64_t)15;
    uint64_t *vec = (uint64_t *)(top + (*sp - top_base));
    uint64_t at = strings;

    *vec++ = argc;
    for (int i = 0; i < argc + envc; i++) {
        *vec++ = at;
        at += strlen(args + (at - strings)) + 1;
        if (i == argc - 1)
            *vec++ = 0;
    }
    if (argc == 0)
        *vec++ = 0;
    *vec++ = 0;
    memcpy(vec, auxv, sizeof(auxv));

    *entry = elf.entry;
    return pml4;
}

static void set_name(struct process *p, const char *path) {
    const char *base = path;
    for (const char *c = path; *c != '\0'; c++)
        if (*c == '/')
            base = c + 1;

    int n = 0;
    for (; n < PROC_NAME_LEN - 1 && base[n] != '\0'; n++)
        p->name[n] = base[n];
    p->name[n] = '\0';
}

static void enter_user(struct interrupt_frame *frame, uint64_t entry, uint64_t sp) {
    memset(frame, 0, sizeof(*frame));
    frame->rip = entry;
    frame->cs = 0x23;
    frame->rflags = 0x202;
    frame->rsp = sp;
    frame->ss = 0x1B;
}

struct process *process_create(const char *path, const uint8_t *image, uint64_t size) {
    struct process *p = free_slot();
    if (p == NULL)
        return NULL;

    uint64_t entry, sp;
    uint64_t pml4 = build_space(image, size, path, strlen(path) + 1, 1, 0, &entry, &sp);
    if (pml4 == 0)
        return NULL;

    struct file *console = kmalloc(sizeof(struct file));
    uint8_t *kstack = kstack_alloc(p - processes);
    if (console == NULL || kstack == NULL) {
        kfree(console);
        vmm_free_address_space(pml4);
        return NULL;
    }

    struct interrupt_frame *frame = (struct interrupt_frame *)(kstack + KERNEL_STACK_SIZE) - 1;
    enter_user(frame, entry, sp);

    set_name(p, path);
    p->pid = next_pid++;
    p->pml4 = pml4;
    p->kernel_stack = kstack;
    p->rsp = (uint64_t)frame;
    p->parent = NULL;
    p->status = 0;
    p->pgid = p->sid = p->pid;
    p->report = 0;
    p->execed = false;

    *console = (struct file){ .node = vfs_lookup("/dev/console"), .flags = O_RDWR, .refs = 3 };
    memset(p->files, 0, sizeof(p->files));
    memset(p->fd_flags, 0, sizeof(p->fd_flags));
    for (int i = 0; i < 3; i++)
        p->files[i] = console;

    memcpy(p->cwd, "/", 2);
    p->mmap_next = USER_MMAP_BASE;
    p->fs_base = 0;
    memset(p->actions, 0, sizeof(p->actions));
    p->sig_mask = 0;
    p->sig_pending = 0;
    p->blocked_in = BLOCKED_NONE;
    p->poll_deadline = 0;
    cpu_init_fpu_state(p->fpu);
    p->state = PROC_READY;
    return p;
}

static const char *cwd(void) {
    return current != NULL && current->cwd[0] != '\0' ? current->cwd : "/";
}

// relative paths start at dir and the result is clean and absolute
static bool absolute_path(const char *dir, const char *path, char *out) {
    char joined[2 * VFS_PATH_MAX];
    uint64_t dir_len = path[0] == '/' ? 0 : strlen(dir);
    uint64_t path_len = strlen(path);

    if (dir_len + 1 + path_len >= sizeof(joined))
        return false;

    memcpy(joined, dir, dir_len);
    joined[dir_len] = '/';
    memcpy(joined + dir_len + 1, path, path_len + 1);
    return vfs_normalize(joined, out);
}

static int read_image(const char *path, uint8_t **image, uint64_t *size) {
    char abs[VFS_PATH_MAX];
    if (!absolute_path(cwd(), path, abs))
        return -ENAMETOOLONG;

    struct vnode *node = vfs_lookup(abs);
    if (node == NULL)
        return -ENOENT;
    if (node->type != VFS_FILE || node->rdev != 0 || node->fifo)
        return -EACCES;
    if (node->size == 0)
        return -ENOEXEC;

    *image = kmalloc(node->size);
    if (*image == NULL)
        return -ENOMEM;
    if (vfs_read(node, 0, (char *)*image, node->size) != (int64_t)node->size) {
        kfree(*image);
        return -EIO;
    }
    *size = node->size;
    return 0;
}

int process_spawn(const char *path) {
    uint8_t *image;
    uint64_t size;
    int err = read_image(path, &image, &size);
    if (err < 0)
        return err;

    struct process *p = process_create(path, image, size);
    kfree(image);
    if (p == NULL)
        return -ENOEXEC;

    kprint("proc: pid %d (%s) started\n", p->pid, p->name);
    return p->pid;
}

int64_t process_fork(struct interrupt_frame *regs) {
    struct process *p = free_slot();
    if (p == NULL)
        return -EAGAIN;

    uint64_t pml4 = vmm_clone_space(current->pml4);
    if (pml4 == 0)
        return -ENOMEM;

    uint8_t *kstack = kstack_alloc(p - processes);
    if (kstack == NULL) {
        vmm_free_address_space(pml4);
        return -ENOMEM;
    }

    struct interrupt_frame *frame = (struct interrupt_frame *)(kstack + KERNEL_STACK_SIZE) - 1;
    *frame = *regs;
    frame->rax = 0;

    memcpy(p->name, current->name, PROC_NAME_LEN);
    memcpy(p->cwd, current->cwd, VFS_PATH_MAX);
    p->pid = next_pid++;
    p->pml4 = pml4;
    p->kernel_stack = kstack;
    p->rsp = (uint64_t)frame;
    p->parent = current;
    p->status = 0;
    p->pgid = current->pgid;
    p->sid = current->sid;
    p->report = 0;
    p->execed = false;
    p->mmap_next = current->mmap_next;
    p->fs_base = current->fs_base;
    memcpy(p->actions, current->actions, sizeof(p->actions));
    p->sig_mask = current->sig_mask;
    p->sig_pending = 0;
    p->blocked_in = BLOCKED_NONE;
    p->poll_deadline = 0;
    // the kernel is built without sse so these are still the user registers
    __asm__ volatile ("fxsave %0" : "=m"(p->fpu));

    for (int i = 0; i < MAX_FILES; i++) {
        p->files[i] = current->files[i];
        p->fd_flags[i] = current->fd_flags[i];
        if (p->files[i] != NULL)
            p->files[i]->refs++;
    }

    p->state = PROC_READY;
    return p->pid;
}

static bool copy_string(uint64_t addr, char *out, uint64_t max, uint64_t *len) {
    for (uint64_t i = 0; i < max; i++) {
        if (!vmm_user_ok(addr + i, 1, false))
            return false;
        out[i] = ((const char *)addr)[i];
        if (out[i] == '\0') {
            *len = i + 1;
            return true;
        }
    }
    return false;
}

static int copy_vector(uint64_t vec, char *out, uint64_t *used, int *count) {
    *count = 0;
    if (vec == 0)
        return 0;

    for (;; vec += sizeof(uint64_t)) {
        if (!vmm_user_ok(vec, sizeof(uint64_t), false))
            return -EFAULT;
        uint64_t str = *(const uint64_t *)vec;
        if (str == 0)
            return 0;

        uint64_t len;
        if (*used >= PAGE_SIZE || !copy_string(str, out + *used, PAGE_SIZE - *used, &len))
            return vmm_user_ok(str, 1, false) ? -E2BIG : -EFAULT;
        *used += len;
        (*count)++;
    }
}

static void file_put(struct file *f) {
    if (--f->refs > 0)
        return;
    if (f->node->ops != NULL && f->node->ops->release != NULL)
        f->node->ops->release(f->node);
    kfree(f);
}

int64_t process_execve(const char *path, uint64_t user_argv, uint64_t user_envp, struct interrupt_frame *regs) {
    char *args = kmalloc(PAGE_SIZE);
    if (args == NULL)
        return -ENOMEM;

    uint64_t used = 0;
    int argc, envc;
    int err = copy_vector(user_argv, args, &used, &argc);
    if (err == 0)
        err = copy_vector(user_envp, args, &used, &envc);

    uint8_t *image = NULL;
    uint64_t size;
    if (err == 0)
        err = read_image(path, &image, &size);

    uint64_t entry, sp, pml4 = 0;
    if (err == 0) {
        pml4 = build_space(image, size, args, used, argc, envc, &entry, &sp);
        if (pml4 == 0)
            err = -ENOEXEC;
    }
    kfree(image);
    kfree(args);
    if (err < 0)
        return err;

    uint64_t old = current->pml4;
    current->pml4 = pml4;
    vmm_write_cr3(pml4);
    vmm_free_address_space(old);

    set_name(current, path);
    signal_reset_on_exec(current);
    current->execed = true;
    current->mmap_next = USER_MMAP_BASE;
    process_set_fs(0);
    cpu_init_fpu_state(current->fpu);
    __asm__ volatile ("fxrstor %0" : : "m"(current->fpu));

    for (int i = 0; i < MAX_FILES; i++) {
        if (current->files[i] != NULL && (current->fd_flags[i] & FD_CLOEXEC)) {
            file_put(current->files[i]);
            current->files[i] = NULL;
        }
    }

    enter_user(regs, entry, sp);
    return 0;
}

// a signal that came in just before keeps the process running so it is not slept through
static void block(int state) {
    if (!signal_waiting(current))
        current->state = state;
}

// minus one is any child zero the own group and below that the group minus pid
static bool wait_covers(int pid, struct process *child) {
    if (pid > 0)
        return child->pid == pid;
    return pid == -1 || child->pgid == (pid == 0 ? current->pgid : -pid);
}

// zero back means no child has anything to tell yet
int process_wait(int pid, int *status, int options) {
    bool found = false;

    for (int i = 0; i < MAX_PROCESSES; i++) {
        struct process *p = &processes[i];
        if (p->parent != current || p->state == PROC_UNUSED || !wait_covers(pid, p))
            continue;

        found = true;
        if (alive(p) && p->report != 0 && (options & (p->report == CONTINUE_STATUS ? WCONTINUED : WUNTRACED))) {
            *status = p->report;
            p->report = 0;
            return p->pid;
        }
        if (p->state != PROC_DEAD && p->state != PROC_ZOMBIE)
            continue;

        *status = p->status;
        p->parent = NULL;
        if (p->state == PROC_ZOMBIE)
            p->state = PROC_UNUSED;
        return p->pid;
    }

    if (!found)
        return -ECHILD;
    if (!(options & WNOHANG))
        block(PROC_WAITING);
    return 0;
}

void process_sleep(uint64_t ms) {
    current->wake_tick = timer_get_ticks() + ms / MS_PER_TICK + 1;
    block(PROC_SLEEPING);
}

// a stop in the middle of a sleep must not end it early
bool process_sleep_again(void) {
    if (timer_get_ticks() >= current->wake_tick)
        return false;
    current->state = PROC_SLEEPING;
    return true;
}

// a poll is retried on every wakeup so the deadline is set on the first try and kept until it returns
bool process_poll_expired(uint64_t ms) {
    uint64_t now = timer_get_ticks();
    if (current->poll_deadline == 0) {
        current->poll_deadline = now + ms / MS_PER_TICK + 1;
        return false;
    }
    return now >= current->poll_deadline;
}

void process_poll_done(void) {
    current->poll_deadline = 0;
}

void process_wake_readers(void) {
    for (int i = 0; i < MAX_PROCESSES; i++)
        if (processes[i].state == PROC_READING)
            processes[i].state = PROC_READY;
}

uint64_t process_retry(struct interrupt_frame *regs) {
    block(PROC_READING);
    process_mark_blocked(BLOCKED_RETRY);
    regs->rip -= INT80_LENGTH;
    return schedule((uint64_t)regs);
}

// only safe on kernel entry since later a cpu may still stand on the stack of a process it just left
void process_free_dead(void) {
    for (int i = 0; i < MAX_PROCESSES; i++) {
        struct process *p = &processes[i];
        if (p->state == PROC_DEAD && p != current) {
            vmm_free_address_space(p->pml4);
            kstack_free(p->kernel_stack);
            p->state = p->parent != NULL ? PROC_ZOMBIE : PROC_UNUSED;
        }
    }
}

static void wake_sleepers(void) {
    uint64_t now = timer_get_ticks();

    for (int i = 0; i < MAX_PROCESSES; i++) {
        struct process *p = &processes[i];
        if (p->state == PROC_SLEEPING && now >= p->wake_tick)
            p->state = PROC_READY;
        if (p->state == PROC_READING && p->poll_deadline != 0 && now >= p->poll_deadline)
            p->state = PROC_READY;
    }
}

uint64_t schedule(uint64_t rsp) {
    if (current == NULL)
        return rsp;

    struct cpu *cpu = this_cpu;
    current->rsp = rsp;
    // the kernel is built without sse so user registers are still intact here
    __asm__ volatile ("fxsave %0" : "=m"(current->fpu));
    if (current->state == PROC_RUNNING)
        current->state = PROC_READY;

    int start = 0;
    if (current != &cpu->idle)
        start = (current - processes) + 1;

    struct process *next = &cpu->idle;
    for (int i = 0; i < MAX_PROCESSES; i++) {
        struct process *p = &processes[(start + i) % MAX_PROCESSES];
        if (p->state == PROC_READY) {
            next = p;
            break;
        }
    }

    current = next;
    current->state = PROC_RUNNING;
    cpu->slice_used = 0;
    cpu->kicked = false;

    if (next != &cpu->idle)
        tss_set_rsp0((uint64_t)next->kernel_stack + KERNEL_STACK_SIZE);
    vmm_write_cr3(next->pml4);
    wrmsr(MSR_FS_BASE, next->fs_base);
    __asm__ volatile ("fxrstor %0" : : "m"(next->fpu));

    return next->rsp;
}

uint64_t schedule_if_needed(uint64_t rsp) {
    if (current == NULL || (current != &this_cpu->idle && current->state == PROC_RUNNING))
        return rsp;
    return schedule(rsp);
}

uint64_t scheduler_tick(uint64_t rsp) {
    if (current == NULL)
        return rsp;
    wake_sleepers();
    if (current != &this_cpu->idle && current->state == PROC_RUNNING && ++this_cpu->slice_used < QUANTUM_TICKS)
        return rsp;
    return schedule(rsp);
}

// idle cpus are woken for ready processes instead of waiting for their next tick
void scheduler_kick(void) {
    int cpu = 0;
    for (int i = 0; i < MAX_PROCESSES; i++) {
        if (processes[i].state != PROC_READY)
            continue;
        while (cpu < MAX_CPUS && (cpus[cpu].running != &cpus[cpu].idle || cpus[cpu].kicked || cpu == cpu_id()))
            cpu++;
        if (cpu == MAX_CPUS)
            return;
        cpus[cpu].kicked = true;
        smp_kick(cpu);
    }
}

// the caller holds the kernel lock once and becomes the idle process of its cpu
void scheduler_enter(void) {
    struct process *idle = &this_cpu->idle;
    memcpy(idle->name, "idle", 5);
    idle->pml4 = vmm_kernel_space();
    cpu_init_fpu_state(idle->fpu);
    idle->state = PROC_RUNNING;
    current = idle;

    kernel_unlock();
    kernel_idle();
}

void scheduler_start(void) {
    __asm__ volatile ("cli");
    kprint("sched: started\n");
    scheduler_enter();
}

// a waiting parent checks its children again on every wakeup
static void tell_parent(struct process *p) {
    struct process *parent = p->parent;
    if (parent == NULL)
        return;
    if (parent->state == PROC_WAITING)
        parent->state = PROC_READY;
    if (!alive(p) || !(parent->actions[SIGCHLD].flags & SA_NOCLDSTOP))
        process_signal(parent, SIGCHLD);
}

// a group is orphaned when no member has a parent in another group of the session that could continue it
// init adopts processes but never continues them
bool process_group_orphaned(int pgid) {
    for (int i = 0; i < MAX_PROCESSES; i++) {
        struct process *p = &processes[i];
        if (alive(p) && p->pgid == pgid && p->parent != NULL && p->parent->pid != 1 && alive(p->parent)
            && p->parent->sid == p->sid && p->parent->pgid != pgid)
            return false;
    }
    return true;
}

// stopped processes nobody can continue anymore would stay forever
static void release_orphans(int pgid) {
    bool stopped = false;
    for (int i = 0; i < MAX_PROCESSES; i++)
        stopped |= processes[i].state == PROC_STOPPED && processes[i].pgid == pgid;
    if (stopped && process_group_orphaned(pgid)) {
        process_signal_group(pgid, SIGHUP);
        process_signal_group(pgid, SIGCONT);
    }
}

static struct process *find(int pid) {
    for (int i = 0; i < MAX_PROCESSES; i++)
        if (processes[i].state != PROC_UNUSED && processes[i].pid == pid)
            return &processes[i];
    return NULL;
}

static void process_kill(struct process *p, int status) {
    for (int i = 0; i < MAX_FILES; i++) {
        if (p->files[i] != NULL) {
            file_put(p->files[i]);
            p->files[i] = NULL;
        }
    }

    p->status = status;
    p->state = PROC_DEAD;
#ifdef SELFTEST
    if (p->pid == 1)
        selftest_finish(status);
#endif

    tell_parent(p);
    if (p->pid == p->sid)
        tty_release(p->sid);
    if (p->parent != NULL && p->parent->sid == p->sid && p->parent->pgid != p->pgid)
        release_orphans(p->pgid);

    struct process *init = find(1);
    if (init != NULL && !alive(init))
        init = NULL;
    for (int i = 0; i < MAX_PROCESSES; i++) {
        struct process *child = &processes[i];
        if (child->state == PROC_UNUSED || child->parent != p)
            continue;
        child->parent = init;
        if (init == NULL && child->state == PROC_ZOMBIE)
            child->state = PROC_UNUSED;
        else if (!alive(child))
            tell_parent(child);
        if (child->sid == p->sid && child->pgid != p->pgid)
            release_orphans(child->pgid);
    }
}

// caller must schedule right after
void process_exit(int status) {
    process_kill(current, status);
}

// caller must schedule right after
void process_stop(int sig) {
    current->state = PROC_STOPPED;
    current->report = STOP_STATUS(sig);
    tell_parent(current);
}

void process_signal(struct process *p, int sig) {
    if (!alive(p))
        return;

    // stops and continues cancel each other even when they are ignored or blocked
    uint64_t bit = SIG_BIT(sig);
    if (sig == SIGCONT) {
        p->sig_pending &= ~STOP_SIGNALS;
        if (p->state == PROC_STOPPED) {
            p->state = PROC_READY;
            p->report = CONTINUE_STATUS;
            tell_parent(p);
        }
    } else if (bit & STOP_SIGNALS) {
        p->sig_pending &= ~SIG_BIT(SIGCONT);
    }
    if (signal_ignored(p, sig))
        return;

    p->sig_pending |= bit;
    bool blocked = p->state == PROC_READING || p->state == PROC_WAITING || p->state == PROC_SLEEPING;
    if ((blocked && (!(p->sig_mask & bit) || sig == SIGKILL)) || (p->state == PROC_STOPPED && sig == SIGKILL))
        p->state = PROC_READY;
}

// signal zero only checks that somebody is there
int process_signal_group(int pgid, int sig) {
    int err = -ESRCH;
    for (int i = 0; i < MAX_PROCESSES; i++) {
        struct process *p = &processes[i];
        if (!alive(p) || p->pgid != pgid)
            continue;
        err = 0;
        if (sig != 0)
            process_signal(p, sig);
    }
    return err;
}

// zero is the own group minus one everybody else and below that the group minus pid
int process_kill_pid(int pid, int sig) {
    if (sig < 0 || sig >= NSIG)
        return -EINVAL;
    if (pid == 0 || pid < -1)
        return process_signal_group(pid == 0 ? current->pgid : -pid, sig);

    bool found = false;
    for (int i = 0; i < MAX_PROCESSES; i++) {
        struct process *p = &processes[i];
        if (!alive(p))
            continue;
        if (pid > 0 ? p->pid != pid : (p->pid == 1 || p == current))
            continue;

        found = true;
        if (sig != 0)
            process_signal(p, sig);
    }
    return found ? 0 : -ESRCH;
}

// a zombie leader still holds its group together until it is reaped
bool process_group_in_session(int pgid, int sid) {
    for (int i = 0; i < MAX_PROCESSES; i++)
        if (processes[i].state != PROC_UNUSED && processes[i].pgid == pgid && processes[i].sid == sid)
            return true;
    return false;
}

int process_setpgid(int pid, int pgid) {
    if (pgid < 0)
        return -EINVAL;

    struct process *p = pid == 0 ? current : find(pid);
    if (p == NULL || (p != current && p->parent != current))
        return -ESRCH;
    if (p != current && p->execed)
        return -EACCES;
    if (pgid == 0)
        pgid = p->pid;
    if (p->sid != current->sid || p->pid == p->sid
        || (pgid != p->pid && !process_group_in_session(pgid, p->sid)))
        return -EPERM;

    p->pgid = pgid;
    return 0;
}

int process_getpgid(int pid) {
    struct process *p = pid == 0 ? current : find(pid);
    return p != NULL ? p->pgid : -ESRCH;
}

int process_getsid(int pid) {
    struct process *p = pid == 0 ? current : find(pid);
    return p != NULL ? p->sid : -ESRCH;
}

int process_setsid(void) {
    for (int i = 0; i < MAX_PROCESSES; i++)
        if (processes[i].state != PROC_UNUSED && processes[i].pgid == current->pid)
            return -EPERM;
    current->sid = current->pgid = current->pid;
    return current->sid;
}

struct process *process_current(void) {
    return current;
}

void process_mark_blocked(int kind) {
    current->blocked_in = kind;
}

static int free_fd(int min_fd) {
    for (int fd = min_fd < 0 ? 0 : min_fd; fd < MAX_FILES; fd++)
        if (current->files[fd] == NULL)
            return fd;
    return -EMFILE;
}

int process_install(struct vnode *node, int flags, int min_fd) {
    int fd = free_fd(min_fd);
    if (fd < 0)
        return fd;

    struct file *f = kmalloc(sizeof(struct file));
    if (f == NULL)
        return -ENOMEM;

    *f = (struct file){ .node = node, .flags = flags & ~O_CLOEXEC, .refs = 1 };
    current->files[fd] = f;
    current->fd_flags[fd] = flags & O_CLOEXEC ? FD_CLOEXEC : 0;
    return fd;
}

int process_open(const char *path, int flags) {
    struct vnode *node;
    int err = process_resolve(path, &node);
    return err < 0 ? err : process_install(node, flags, 0);
}

int process_resolve(const char *path, struct vnode **node) {
    char abs[VFS_PATH_MAX];
    if (!absolute_path(cwd(), path, abs))
        return -ENAMETOOLONG;

    *node = vfs_lookup(abs);
    return *node != NULL ? 0 : -ENOENT;
}

int process_dup(int fd, int newfd, int min_fd) {
    struct file *f = process_file(fd);
    if (f == NULL)
        return -EBADF;

    if (newfd < 0) {
        newfd = free_fd(min_fd);
        if (newfd < 0)
            return newfd;
    } else if (newfd >= MAX_FILES) {
        return -EBADF;
    } else if (newfd == fd) {
        return newfd;
    } else if (current->files[newfd] != NULL) {
        process_close(newfd);
    }

    f->refs++;
    current->files[newfd] = f;
    current->fd_flags[newfd] = 0;
    return newfd;
}

int process_get_fd_flags(int fd) {
    return process_file(fd) != NULL ? current->fd_flags[fd] : -EBADF;
}

int process_set_fd_flags(int fd, int flags) {
    if (process_file(fd) == NULL)
        return -EBADF;
    current->fd_flags[fd] = flags & FD_CLOEXEC;
    return 0;
}

int process_getpid(void) {
    return current->pid;
}

int process_getppid(void) {
    return current->parent != NULL ? current->parent->pid : 0;
}

struct file *process_file(int fd) {
    if (fd < 0 || fd >= MAX_FILES)
        return NULL;
    return current->files[fd];
}

int process_close(int fd) {
    struct file *f = process_file(fd);
    if (f == NULL)
        return -EBADF;

    current->files[fd] = NULL;
    file_put(f);
    return 0;
}

int process_chdir(const char *path) {
    char abs[VFS_PATH_MAX];
    if (!absolute_path(cwd(), path, abs))
        return -ENAMETOOLONG;

    struct vnode *node = vfs_lookup(abs);
    if (node == NULL)
        return -ENOENT;
    if (node->type != VFS_DIR)
        return -ENOTDIR;

    memcpy(current->cwd, abs, strlen(abs) + 1);
    return 0;
}

const char *process_cwd(void) {
    return cwd();
}

static void unmap_range(uint64_t start, uint64_t len) {
    for (uint64_t page = start; page < start + len; page += PAGE_SIZE) {
        uint64_t phys = vmm_unmap_page_in(current->pml4, page);
        if (phys != 0)
            pmm_free_page(phys);
    }
}

// anonymous memory from a bump pointer so unmapped holes are never handed out again
int64_t process_mmap(uint64_t len, int prot) {
    if (len == 0 || len > USER_MMAP_END - current->mmap_next)
        return -ENOMEM;
    len = (len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);

    uint64_t base = current->mmap_next;

    // prot none only reserves the range so any touch faults
    if (prot != 0) {
        uint64_t flags = (prot & PROT_WRITE ? PTE_WRITE : 0) | (prot & PROT_EXEC ? 0 : PTE_NX);
        for (uint64_t off = 0; off < len; off += PAGE_SIZE) {
            if (map_new_page(current->pml4, base + off, flags) == 0) {
                unmap_range(base, off);
                return -ENOMEM;
            }
        }
    }

    current->mmap_next += len;
    return base;
}

// only the mmap area so the image and stack stay safe
int64_t process_munmap(uint64_t addr, uint64_t len) {
    if ((addr & (PAGE_SIZE - 1)) || len == 0 || addr < USER_MMAP_BASE
        || addr >= current->mmap_next || len > current->mmap_next - addr)
        return -EINVAL;

    unmap_range(addr, (len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1));
    return 0;
}

// lower half only so wrmsr never sees a non canonical address
int64_t process_set_fs(uint64_t addr) {
    if (addr >= USER_SPACE_END)
        return -EINVAL;

    current->fs_base = addr;
    wrmsr(MSR_FS_BASE, addr);
    return 0;
}
