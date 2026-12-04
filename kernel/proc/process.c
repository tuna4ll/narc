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
#include "errno.h"
#include "cpu.h"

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
static struct process *current = NULL;
static struct process idle;
static int next_pid = 1;
static uint64_t slice_used = 0;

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

// args is nul separated words like hello then world
struct process *process_create(const char *args, uint64_t args_len, const uint8_t *image, uint64_t size) {
    if (args_len == 0 || args_len > ARGS_MAX || args[args_len - 1] != '\0')
        return NULL;

    struct process *p = NULL;
    for (int i = 0; i < MAX_PROCESSES; i++) {
        if (processes[i].state == PROC_UNUSED) {
            p = &processes[i];
            break;
        }
    }
    if (p == NULL)
        return NULL;

    uint64_t pml4 = vmm_new_address_space();
    if (pml4 == 0)
        return NULL;

    struct elf_info elf;
    if (!load_elf(pml4, image, size, &elf)) {
        vmm_free_address_space(pml4);
        return NULL;
    }

    uint64_t top_phys = 0;
    for (uint64_t i = 1; i <= USER_STACK_PAGES; i++) {
        uint64_t phys = map_new_page(pml4, USER_STACK_TOP - i * PAGE_SIZE, PTE_WRITE | PTE_NX);
        if (phys == 0) {
            vmm_free_address_space(pml4);
            return NULL;
        }
        if (i == 1)
            top_phys = phys;
    }

    // sysv layout argc argv null envp null auxv all in the top stack page
    uint8_t *top = vmm_phys_to_virt(top_phys);
    uint64_t top_base = USER_STACK_TOP - PAGE_SIZE;
    uint64_t strings = USER_STACK_TOP - args_len;
    memcpy(top + (strings - top_base), args, args_len);

    int argc = 0;
    for (uint64_t i = 0; i < args_len; i++)
        if (args[i] == '\0')
            argc++;

    uint64_t auxv[] = {
        AT_PHDR, elf.phdr, AT_PHENT, sizeof(struct elf_segment), AT_PHNUM, elf.phnum,
        AT_PAGESZ, PAGE_SIZE, AT_ENTRY, elf.entry, AT_NULL, 0,
    };
    // no phdr means a null pair here which still ends the list for a reader
    if (elf.phdr == 0)
        auxv[0] = auxv[1] = 0;

    uint64_t words = 1 + (argc + 1) + 1 + sizeof(auxv) / sizeof(auxv[0]);
    uint64_t sp = (strings - words * sizeof(uint64_t)) & ~(uint64_t)15;
    uint64_t *vec = (uint64_t *)(top + (sp - top_base));
    uint64_t at = strings;

    *vec++ = argc;
    for (int i = 0; i < argc; i++) {
        *vec++ = at;
        while (args[at - strings] != '\0')
            at++;
        at++;
    }
    *vec++ = 0;
    *vec++ = 0;
    memcpy(vec, auxv, sizeof(auxv));

    uint8_t *kstack = kstack_alloc(p - processes);
    if (kstack == NULL) {
        vmm_free_address_space(pml4);
        return NULL;
    }

    struct interrupt_frame *frame = (struct interrupt_frame *)(kstack + KERNEL_STACK_SIZE) - 1;
    memset(frame, 0, sizeof(*frame));
    frame->rip = elf.entry;
    frame->cs = 0x23;
    frame->rflags = 0x202;
    frame->rsp = sp;
    frame->ss = 0x1B;

    int n = 0;
    for (; n < PROC_NAME_LEN - 1 && args[n] != '\0'; n++)
        p->name[n] = args[n];
    p->name[n] = '\0';

    p->pid = next_pid++;
    p->pml4 = pml4;
    p->kernel_stack = kstack;
    p->rsp = (uint64_t)frame;
    p->parent = NULL;
    p->exit_code = 0;
    memset(p->files, 0, sizeof(p->files));

    // stdin stdout and stderr
    struct vnode *console = vfs_lookup("/dev/console");
    for (int i = 0; i < 3; i++)
        p->files[i].node = console;

    memcpy(p->cwd, "/", 2);
    p->mmap_next = USER_MMAP_BASE;
    p->fs_base = 0;
    cpu_init_fpu_state(p->fpu);
    p->state = PROC_READY;

    kprint("proc: pid %d (%s) started\n", p->pid, p->name);

    return p;
}

// squeeze spaces into single nuls and return the packed length
static uint64_t split_args(char *s) {
    uint64_t out = 0;
    bool in_word = false;

    for (uint64_t i = 0; s[i] != '\0'; i++) {
        if (s[i] == ' ') {
            if (in_word)
                s[out++] = '\0';
            in_word = false;
            continue;
        }
        in_word = true;
        s[out++] = s[i];
    }
    if (in_word)
        s[out++] = '\0';
    return out;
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

static bool has_slash(const char *s) {
    for (; *s != '\0'; s++)
        if (*s == '/')
            return true;
    return false;
}

int process_spawn(char *line) {
    uint64_t len = split_args(line);
    if (len == 0)
        return -ENOENT;

    // bare names come from bin like a fixed search path
    char path[VFS_PATH_MAX];
    if (!absolute_path(has_slash(line) ? cwd() : "/bin", line, path))
        return -ENAMETOOLONG;

    struct vnode *node = vfs_lookup(path);
    if (node == NULL)
        return -ENOENT;
    if (node->type != VFS_FILE)
        return -EACCES;
    if (node->size == 0)
        return -ENOEXEC;

    // checked here so a full table is not reported as a bad image
    bool slot = false;
    for (int i = 0; i < MAX_PROCESSES; i++)
        if (processes[i].state == PROC_UNUSED)
            slot = true;
    if (!slot)
        return -EAGAIN;

    uint8_t *image = kmalloc(node->size);
    if (image == NULL)
        return -ENOMEM;

    struct process *p = NULL;
    int err = -EIO;
    if (vfs_read(node, 0, (char *)image, node->size) == (int64_t)node->size) {
        p = process_create(line, len, image, node->size);
        err = -ENOEXEC;
    }
    kfree(image);

    if (p == NULL)
        return err;

    memcpy(p->cwd, cwd(), strlen(cwd()) + 1);
    p->parent = current;
    return p->pid;
}

int process_wait(int pid, int *exit_code) {
    for (int i = 0; i < MAX_PROCESSES; i++) {
        struct process *p = &processes[i];
        if (p->parent != current || p->pid != pid)
            continue;

        if (p->state != PROC_DEAD && p->state != PROC_ZOMBIE) {
            current->state = PROC_WAITING;
            current->wait_pid = pid;
            return 0;
        }

        *exit_code = p->exit_code;
        p->parent = NULL;
        if (p->state == PROC_ZOMBIE)
            p->state = PROC_UNUSED;
        return 1;
    }
    return -ECHILD;
}

void process_sleep(uint64_t ms) {
    current->wake_tick = timer_get_ticks() + ms / MS_PER_TICK + 1;
    current->state = PROC_SLEEPING;
}

void process_block_read(void) {
    current->state = PROC_READING;
}

void process_wake_readers(void) {
    for (int i = 0; i < MAX_PROCESSES; i++)
        if (processes[i].state == PROC_READING)
            processes[i].state = PROC_READY;
}

static void free_dead_processes(void) {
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
    }
}

uint64_t schedule(uint64_t rsp) {
    if (current == NULL)
        return rsp;

    current->rsp = rsp;
    // the kernel is built without sse so user registers are still intact here
    __asm__ volatile ("fxsave %0" : "=m"(current->fpu));
    if (current->state == PROC_RUNNING)
        current->state = PROC_READY;

    free_dead_processes();

    int start = 0;
    if (current != &idle)
        start = (current - processes) + 1;

    struct process *next = &idle;
    for (int i = 0; i < MAX_PROCESSES; i++) {
        struct process *p = &processes[(start + i) % MAX_PROCESSES];
        if (p->state == PROC_READY) {
            next = p;
            break;
        }
    }

    current = next;
    current->state = PROC_RUNNING;
    slice_used = 0;

    if (next != &idle)
        tss_set_rsp0((uint64_t)next->kernel_stack + KERNEL_STACK_SIZE);
    vmm_write_cr3(next->pml4);
    wrmsr(MSR_FS_BASE, next->fs_base);
    __asm__ volatile ("fxrstor %0" : : "m"(next->fpu));

    return next->rsp;
}

uint64_t schedule_if_needed(uint64_t rsp) {
    if (current == NULL || (current != &idle && current->state == PROC_RUNNING))
        return rsp;
    return schedule(rsp);
}

uint64_t scheduler_tick(uint64_t rsp) {
    if (current == NULL)
        return rsp;
    wake_sleepers();
    if (current != &idle && current->state == PROC_RUNNING && ++slice_used < QUANTUM_TICKS)
        return rsp;
    return schedule(rsp);
}

void scheduler_start(void) {
    idle.pid = 0;
    memcpy(idle.name, "idle", 5);
    idle.pml4 = vmm_kernel_space();
    cpu_init_fpu_state(idle.fpu);
    idle.state = PROC_RUNNING;
    current = &idle;

    kprint("sched: started\n");
    kernel_idle();
}

static void process_kill(struct process *p, int code) {
    kprint("proc: pid %d (%s) exited with code %d\n", p->pid, p->name, code);

    p->exit_code = code;
    p->state = PROC_DEAD;

    struct process *parent = p->parent;
    if (parent != NULL && parent->state == PROC_WAITING && parent->wait_pid == p->pid)
        parent->state = PROC_READY;

    for (int i = 0; i < MAX_PROCESSES; i++) {
        struct process *child = &processes[i];
        if (child->state != PROC_UNUSED && child->parent == p) {
            child->parent = NULL;
            if (child->state == PROC_ZOMBIE)
                child->state = PROC_UNUSED;
        }
    }
}

// caller must schedule right after
void process_exit(int code) {
    process_kill(current, code);
}

// ctrl c kills the waited child at the end of the wait chain
void process_interrupt(void) {
    for (int i = 0; i < MAX_PROCESSES; i++) {
        struct process *p = &processes[i];
        struct process *parent = p->parent;

        if (parent != NULL && parent->state == PROC_WAITING && parent->wait_pid == p->pid
            && p->state != PROC_WAITING) {
            process_kill(p, -2);
        }
    }
}

int process_open(const char *path) {
    char abs[VFS_PATH_MAX];
    if (!absolute_path(cwd(), path, abs))
        return -ENAMETOOLONG;

    struct vnode *node = vfs_lookup(abs);
    if (node == NULL)
        return -ENOENT;

    for (int i = 0; i < MAX_FILES; i++) {
        struct file *f = &current->files[i];
        if (f->node == NULL) {
            f->node = node;
            f->offset = 0;
            return i;
        }
    }
    return -EMFILE;
}

int process_resolve(const char *path, struct vnode **node) {
    char abs[VFS_PATH_MAX];
    if (!absolute_path(cwd(), path, abs))
        return -ENAMETOOLONG;

    *node = vfs_lookup(abs);
    return *node != NULL ? 0 : -ENOENT;
}

// shortcut: the copy has its own offset unlike linux where both share one, upgrade with fork
int process_dup(int fd, int newfd) {
    struct file *f = process_file(fd);
    if (f == NULL)
        return -EBADF;

    if (newfd < 0) {
        for (newfd = 0; newfd < MAX_FILES && current->files[newfd].node != NULL; newfd++)
            ;
        if (newfd == MAX_FILES)
            return -EMFILE;
    } else if (newfd >= MAX_FILES) {
        return -EBADF;
    }

    if (newfd != fd)
        current->files[newfd] = *f;
    return newfd;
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

    struct file *f = &current->files[fd];
    return f->node != NULL ? f : NULL;
}

int process_close(int fd) {
    struct file *f = process_file(fd);
    if (f == NULL)
        return -EBADF;

    f->node = NULL;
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
