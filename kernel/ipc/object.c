#include <stddef.h>

#include "ipc.h"
#include "errno.h"
#include "heap.h"
#include "mem.h"
#include "pmm.h"
#include "process.h"
#include "vmm.h"

#define MAX_MEMORY_PAGES 4096

static struct object *dead;

struct object *object_init(struct object *o, int type) {
    o->type = type;
    o->refs = 1;
    return o;
}

void object_put(struct object *o) {
    if (--o->refs > 0)
        return;
    o->next_dead = dead;
    dead = o;
}

void ipc_reap(void) {
    while (dead != NULL) {
        struct object *o = dead;
        dead = o->next_dead;

        if (o->type == OBJECT_MEMORY)
            memory_destroy((struct memory *)o);
        else if (o->type == OBJECT_QUEUE)
            queue_destroy((struct queue *)o);
        else if (o->type == OBJECT_LANE)
            lane_destroy((struct lane *)o);
        kfree(o);
    }
}

// takes over the reference of the caller only when it works
int64_t handle_install(struct process *p, struct object *o, uint32_t rights) {
    for (int i = 0; i < MAX_HANDLES; i++) {
        if (p->handles[i].object == NULL) {
            p->handles[i] = (struct handle){ o, rights };
            return i + 1;
        }
    }
    return -EMFILE;
}

int64_t handle_get(int64_t handle, int type, uint32_t rights, struct handle **out) {
    if (handle < 1 || handle > MAX_HANDLES)
        return -EBADF;
    struct handle *h = &process_current()->handles[handle - 1];
    if (h->object == NULL || (type != OBJECT_ANY && h->object->type != type))
        return -EBADF;
    if ((h->rights & rights) != rights)
        return -EACCES;
    *out = h;
    return 0;
}

// a copy never has more rights than the original except that it may be marked to survive fork
int64_t handle_dup(int64_t handle, uint32_t rights) {
    struct handle *h;
    int64_t err = handle_get(handle, OBJECT_ANY, NARC_TRANSFER, &h);
    if (err < 0)
        return err;

    int64_t copy = handle_install(process_current(), h->object, rights & (h->rights | NARC_INHERIT));
    if (copy > 0)
        h->object->refs++;
    return copy;
}

struct memory *memory_create(uint64_t pages) {
    struct memory *m = kcalloc(1, sizeof(struct memory) + pages * sizeof(uint64_t));
    if (m == NULL)
        return NULL;
    object_init(&m->object, OBJECT_MEMORY);

    for (; m->pages < pages; m->pages++) {
        uint64_t phys = pmm_alloc_page();
        if (phys == 0) {
            memory_destroy(m);
            kfree(m);
            return NULL;
        }
        memset(vmm_phys_to_virt(phys), 0, PAGE_SIZE);
        m->phys[m->pages] = phys;
    }
    return m;
}

void memory_destroy(struct memory *m) {
    for (uint64_t i = 0; i < m->pages; i++)
        pmm_free_page(m->phys[i]);
}

static void unmap_pages(uint64_t pml4, uint64_t base, uint64_t pages) {
    for (uint64_t i = 0; i < pages; i++)
        vmm_unmap_page_in(pml4, base + i * PAGE_SIZE);
}

int64_t memory_map(struct process *p, struct memory *m, bool write, bool inherit) {
    struct mapping *slot = NULL;
    for (int i = 0; i < MAX_MAPPINGS && slot == NULL; i++)
        if (p->mappings[i].memory == NULL)
            slot = &p->mappings[i];
    if (slot == NULL || m->pages * PAGE_SIZE > USER_MMAP_END - p->mmap_next)
        return -ENOMEM;

    uint64_t base = p->mmap_next;
    uint64_t flags = PTE_USER | PTE_NX | PTE_SHARED | (write ? PTE_WRITE : 0);
    for (uint64_t i = 0; i < m->pages; i++) {
        if (!vmm_map_page_in(p->pml4, base + i * PAGE_SIZE, m->phys[i], flags)) {
            unmap_pages(p->pml4, base, i);
            return -ENOMEM;
        }
    }

    p->mmap_next += m->pages * PAGE_SIZE;
    m->object.refs++;
    *slot = (struct mapping){ m, base, inherit };
    return base;
}

int64_t ipc_memory_create(uint64_t size) {
    if (size == 0 || size > MAX_MEMORY_PAGES * PAGE_SIZE)
        return -EINVAL;

    struct memory *m = memory_create((size + PAGE_SIZE - 1) / PAGE_SIZE);
    if (m == NULL)
        return -ENOMEM;
    int64_t handle = handle_install(process_current(), &m->object, NARC_READ | NARC_WRITE | NARC_TRANSFER);
    if (handle < 0)
        object_put(&m->object);
    return handle;
}

int64_t ipc_memory_map(int64_t handle, bool write) {
    struct handle *h;
    int64_t err = handle_get(handle, OBJECT_MEMORY, NARC_READ | (write ? NARC_WRITE : 0), &h);
    return err < 0 ? err : memory_map(process_current(), (struct memory *)h->object, write, true);
}

static void mapping_remove(struct process *p, struct mapping *map) {
    unmap_pages(p->pml4, map->base, map->memory->pages);
    object_put(&map->memory->object);
    map->memory = NULL;
}

int64_t ipc_memory_unmap(uint64_t addr) {
    struct process *p = process_current();
    for (int i = 0; i < MAX_MAPPINGS; i++) {
        struct mapping *map = &p->mappings[i];
        // the ring of a queue goes away with its handle
        if (map->memory != NULL && map->base == addr && map->inherit) {
            mapping_remove(p, map);
            return 0;
        }
    }
    return -EINVAL;
}

int64_t handle_close(int64_t handle) {
    struct handle *h;
    int64_t err = handle_get(handle, OBJECT_ANY, 0, &h);
    if (err < 0)
        return err;

    struct process *p = process_current();
    if (h->object->type == OBJECT_QUEUE)
        for (int i = 0; i < MAX_MAPPINGS; i++)
            if (p->mappings[i].memory == ((struct queue *)h->object)->memory)
                mapping_remove(p, &p->mappings[i]);
    object_put(h->object);
    h->object = NULL;
    return 0;
}

// the page tables were already cloned with the shared pages in place
void ipc_fork(struct process *parent, struct process *child) {
    for (int i = 0; i < MAX_HANDLES; i++) {
        child->handles[i] = parent->handles[i];
        if (child->handles[i].object == NULL)
            continue;
        if (child->handles[i].rights & NARC_INHERIT)
            child->handles[i].object->refs++;
        else
            child->handles[i].object = NULL;
    }

    for (int i = 0; i < MAX_MAPPINGS; i++) {
        struct mapping *map = &child->mappings[i];
        *map = parent->mappings[i];
        if (map->memory == NULL)
            continue;
        if (map->inherit) {
            map->memory->object.refs++;
        } else {
            unmap_pages(child->pml4, map->base, map->memory->pages);
            map->memory = NULL;
        }
    }
}

void ipc_close_handles(struct process *p, bool keep_inherited) {
    for (int i = 0; i < MAX_HANDLES; i++) {
        struct handle *h = &p->handles[i];
        if (h->object == NULL || (keep_inherited && (h->rights & NARC_INHERIT)))
            continue;
        object_put(h->object);
        h->object = NULL;
    }
}

// only once the address space is gone
void ipc_drop_mappings(struct process *p) {
    for (int i = 0; i < MAX_MAPPINGS; i++) {
        if (p->mappings[i].memory != NULL)
            object_put(&p->mappings[i].memory->object);
        p->mappings[i].memory = NULL;
    }
}

bool ipc_range_mapped(struct process *p, uint64_t addr, uint64_t len) {
    for (int i = 0; i < MAX_MAPPINGS; i++) {
        struct mapping *map = &p->mappings[i];
        if (map->memory != NULL && addr < map->base + map->memory->pages * PAGE_SIZE && map->base < addr + len)
            return true;
    }
    return false;
}
