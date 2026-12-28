#ifndef IPC_H
#define IPC_H

#include <stdbool.h>
#include <stdint.h>

#include "narc.h"
#include "idt.h"

#define MAX_HANDLES 64
#define MAX_MAPPINGS 16

struct process;

enum object_type {
    OBJECT_ANY,
    OBJECT_MEMORY,
    OBJECT_QUEUE,
    OBJECT_LANE,
};

struct object {
    int type;
    int refs;
    struct object *next_dead;
};

struct handle {
    struct object *object;
    uint32_t rights;
};

struct memory {
    struct object object;
    uint64_t pages;
    uint64_t phys[];
};

struct mapping {
    struct memory *memory;
    uint64_t base;
    bool inherit;
};

struct op;

struct op_list {
    struct op *first;
    struct op *last;
};

struct queue {
    struct object object;
    struct process *owner;
    struct memory *memory;
    uint32_t entries;
    uint32_t head;
    uint32_t pending;
};

struct lane {
    struct object object;
    struct lane *peer;
    struct op_list out;
    struct op_list in;
};

struct object *object_init(struct object *o, int type);
void object_put(struct object *o);
int64_t handle_install(struct process *p, struct object *o, uint32_t rights);
int64_t handle_get(int64_t handle, int type, uint32_t rights, struct handle **out);

struct memory *memory_create(uint64_t pages);
void memory_destroy(struct memory *m);
int64_t memory_map(struct process *p, struct memory *m, bool write, bool inherit);
void queue_destroy(struct queue *q);
void lane_destroy(struct lane *l);

int64_t handle_close(int64_t handle);
int64_t handle_dup(int64_t handle, uint32_t rights);
int64_t ipc_memory_create(uint64_t size);
int64_t ipc_memory_map(int64_t handle, bool write);
int64_t ipc_memory_unmap(uint64_t addr);
int64_t ipc_queue_create(uint32_t entries, uint64_t user_ring);
int64_t ipc_timer(int64_t queue, uint64_t ms, uint64_t context);
int64_t ipc_lane_create(uint64_t user_handles);
int64_t ipc_submit(int64_t queue, int64_t lane, uint64_t user_actions, uint64_t count);
bool ipc_queue_empty(struct queue *q);

uint64_t ipc_syscall(struct interrupt_frame *regs);
void ipc_tick(void);
// objects without references wait for this so destroying one never recurses into another
void ipc_reap(void);

void ipc_fork(struct process *parent, struct process *child);
void ipc_close_handles(struct process *p, bool keep_inherited);
void ipc_drop_mappings(struct process *p);
bool ipc_range_mapped(struct process *p, uint64_t addr, uint64_t len);

#endif
