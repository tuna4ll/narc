#ifndef IPC_H
#define IPC_H

#include <narc.h>
#include <stddef.h>

static inline long narc_call(long n, long a, long b, long c, long d) {
    long r;
    register long r10 __asm__("r10") = d;
    __asm__ volatile ("int $0x80" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10) : "memory");
    return r;
}

#define handle_close(h) narc_call(NARC_HANDLE_CLOSE, h, 0, 0, 0)
#define handle_dup(h, rights) narc_call(NARC_HANDLE_DUP, h, rights, 0, 0)
#define memory_create(size) narc_call(NARC_MEMORY_CREATE, size, 0, 0, 0)
#define memory_map(h, write) narc_call(NARC_MEMORY_MAP, h, write, 0, 0)
#define memory_unmap(addr) narc_call(NARC_MEMORY_UNMAP, addr, 0, 0, 0)
#define lane_create(pair) narc_call(NARC_LANE_CREATE, (long)(pair), 0, 0, 0)

struct queue {
    long handle;
    struct narc_ring *ring;
};

// the first field of whatever waits for an event, done runs from queue_run
struct task {
    void (*done)(struct task *t, const struct narc_event *e);
};

long queue_open(struct queue *q, unsigned entries);
// sleeps until an event comes
void queue_next(struct queue *q, struct narc_event *e);
void queue_run(struct queue *q) __attribute__((noreturn));
long timer_start(struct queue *q, unsigned long ms, void *context);

long lane_submit(struct queue *q, long lane, const struct narc_action *actions, int count);
long lane_send(struct queue *q, long lane, const void *buf, size_t len, void *context);
long lane_recv(struct queue *q, long lane, void *buf, size_t len, void *context);

#endif
