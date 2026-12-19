#include <stdint.h>

#include "pipe.h"
#include "heap.h"
#include "mem.h"
#include "process.h"

#define PIPE_SIZE 4096

struct pipe {
    struct vnode ends[2];
    char buf[PIPE_SIZE];
    uint64_t head;
    uint64_t tail;
    int open_ends;
};

static struct pipe *pipe_of(struct vnode *node) {
    return (struct pipe *)node->data;
}

static int64_t pipe_read(struct vnode *node, uint64_t offset, char *buf, uint64_t len) {
    (void)offset;
    struct pipe *p = pipe_of(node);

    if (p->head == p->tail)
        return p->ends[1].data != NULL ? VFS_AGAIN : 0;

    uint64_t n = 0;
    while (n < len && p->tail != p->head)
        buf[n++] = p->buf[p->tail++ % PIPE_SIZE];

    process_wake_readers();
    return n;
}

static int64_t pipe_write(struct vnode *node, uint64_t offset, const char *buf, uint64_t len) {
    (void)offset;
    struct pipe *p = pipe_of(node);

    // shortcut: no SIGPIPE yet so the writer only gets the error
    if (p->ends[0].data == NULL)
        return -EPIPE;
    uint64_t space = PIPE_SIZE - (p->head - p->tail);
    if (space == 0 || (len <= PIPE_SIZE && space < len))
        return VFS_AGAIN;

    uint64_t n = 0;
    while (n < len && p->head - p->tail < PIPE_SIZE)
        p->buf[p->head++ % PIPE_SIZE] = buf[n++];

    process_wake_readers();
    return n;
}

static int pipe_read_poll(struct vnode *node) {
    struct pipe *p = pipe_of(node);
    if (p->ends[1].data == NULL)
        return POLLIN | POLLHUP;
    return p->head != p->tail ? POLLIN : 0;
}

static int pipe_write_poll(struct vnode *node) {
    struct pipe *p = pipe_of(node);
    if (p->ends[0].data == NULL)
        return POLLOUT | POLLERR;
    return p->head - p->tail < PIPE_SIZE ? POLLOUT : 0;
}

static void pipe_release(struct vnode *node) {
    struct pipe *p = pipe_of(node);
    node->data = NULL;
    process_wake_readers();

    if (--p->open_ends == 0)
        kfree(p);
}

static const struct vnode_ops read_ops = {
    .read = pipe_read,
    .release = pipe_release,
    .poll = pipe_read_poll,
};

static const struct vnode_ops write_ops = {
    .write = pipe_write,
    .release = pipe_release,
    .poll = pipe_write_poll,
};

bool pipe_create(struct vnode **read_end, struct vnode **write_end) {
    struct pipe *p = kmalloc(sizeof(struct pipe));
    if (p == NULL)
        return false;

    memset(p, 0, sizeof(*p));
    p->open_ends = 2;
    for (int i = 0; i < 2; i++) {
        p->ends[i].type = VFS_FILE;
        p->ends[i].fifo = true;
        p->ends[i].data = p;
        p->ends[i].ops = i == 0 ? &read_ops : &write_ops;
    }

    *read_end = &p->ends[0];
    *write_end = &p->ends[1];
    return true;
}
