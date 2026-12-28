#include <errno.h>
#include <stdlib.h>

#include "ipc.h"

long queue_open(struct queue *q, unsigned entries) {
    q->handle = narc_call(NARC_QUEUE_CREATE, entries, (long)&q->ring, 0, 0);
    return q->handle < 0 ? q->handle : 0;
}

void queue_next(struct queue *q, struct narc_event *e) {
    unsigned tail = q->ring->tail;
    while (__atomic_load_n(&q->ring->head, __ATOMIC_ACQUIRE) == tail)
        if (narc_call(NARC_QUEUE_WAIT, q->handle, 0, 0, 0) == -EBADF)
            abort();

    const struct narc_event *events = (const void *)((const char *)q->ring + NARC_RING_EVENTS);
    *e = events[tail & (q->ring->entries - 1)];
    __atomic_store_n(&q->ring->tail, tail + 1, __ATOMIC_RELEASE);
}

void queue_run(struct queue *q) {
    for (;;) {
        struct narc_event e;
        queue_next(q, &e);
        struct task *t = (struct task *)e.context;
        t->done(t, &e);
    }
}

long timer_start(struct queue *q, unsigned long ms, void *context) {
    return narc_call(NARC_TIMER, q->handle, ms, (long)context, 0);
}

long lane_submit(struct queue *q, long lane, const struct narc_action *actions, int count) {
    return narc_call(NARC_SUBMIT, q->handle, lane, (long)actions, count);
}

long lane_send(struct queue *q, long lane, const void *buf, size_t len, void *context) {
    struct narc_action a = { .type = NARC_SEND, .buffer = (uint64_t)buf, .length = len, .context = (uint64_t)context };
    return lane_submit(q, lane, &a, 1);
}

long lane_recv(struct queue *q, long lane, void *buf, size_t len, void *context) {
    struct narc_action a = { .type = NARC_RECV, .buffer = (uint64_t)buf, .length = len, .context = (uint64_t)context };
    return lane_submit(q, lane, &a, 1);
}
