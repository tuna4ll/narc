#ifndef VFS_H
#define VFS_H

#include <stdbool.h>
#include <stdint.h>

#include "errno.h"

#define VFS_FILE 1
#define VFS_DIR  2

#define VFS_NAME_LEN 128
#define VFS_PATH_MAX 256

// read returns this when the caller should sleep and retry
#define VFS_AGAIN (-EAGAIN)
// the caller got a signal and runs the syscall again after it, never seen by userspace
#define VFS_RESTART (-512)

#define POLLIN   0x1
#define POLLOUT  0x4
#define POLLERR  0x8
#define POLLHUP  0x10
#define POLLNVAL 0x20

struct vnode;

struct vnode_ops {
    int64_t (*read)(struct vnode *node, uint64_t offset, char *buf, uint64_t len);
    int64_t (*write)(struct vnode *node, uint64_t offset, const char *buf, uint64_t len);
    struct vnode *(*lookup)(struct vnode *dir, const char *name);
    struct vnode *(*readdir)(struct vnode *dir, uint64_t index);
    int64_t (*ioctl)(struct vnode *node, uint64_t request, uint64_t arg);
    // called when the last description of the node is closed
    void (*release)(struct vnode *node);
    // which poll events would not block right now, missing means always ready
    int (*poll)(struct vnode *node);
};

struct vnode {
    char name[VFS_NAME_LEN];
    int type;
    uint64_t size;
    const struct vnode_ops *ops;
    const void *data;
    // seek makes no sense on a terminal and isatty asks for this
    bool tty;
    // device number for character devices and zero for everything else
    uint64_t rdev;
    bool fifo;
    // only used by in memory filesystems
    struct vnode *parent;
};

bool vfs_mount(const char *path, struct vnode *root);
bool vfs_normalize(const char *path, char *out);
struct vnode *vfs_lookup(const char *path);
struct vnode *vfs_child(struct vnode *dir, uint64_t index);
int64_t vfs_read(struct vnode *node, uint64_t offset, char *buf, uint64_t len);
int64_t vfs_write(struct vnode *node, uint64_t offset, const char *buf, uint64_t len);

struct vnode *vfs_table_lookup(struct vnode *nodes, uint64_t count, struct vnode *dir, const char *name);
struct vnode *vfs_table_child(struct vnode *nodes, uint64_t count, struct vnode *dir, uint64_t index);

#endif
