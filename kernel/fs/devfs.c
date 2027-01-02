#include <stdint.h>

#include "devfs.h"
#include "tty.h"
#include "terminal.h"

#define DEVFS_NODES 4
#define DEV(major, minor) (((major) << 8) | (minor))

static struct vnode nodes[DEVFS_NODES];

static int64_t console_read(struct vnode *node, uint64_t offset, char *buf, uint64_t len) {
    (void)node;
    (void)offset;

    return tty_read(buf, len);
}

static int64_t console_write(struct vnode *node, uint64_t offset, const char *buf, uint64_t len) {
    (void)node;
    (void)offset;

    int64_t err = tty_check_write();
    if (err < 0)
        return err;
    for (uint64_t i = 0; i < len; i++)
        terminal_putchar(buf[i]);
    return len;
}

static int64_t console_ioctl(struct vnode *node, uint64_t request, uint64_t arg) {
    (void)node;
    return tty_ioctl(request, arg);
}

static int console_poll(struct vnode *node) {
    (void)node;
    return tty_poll();
}

static int64_t null_read(struct vnode *node, uint64_t offset, char *buf, uint64_t len) {
    (void)node;
    (void)offset;
    (void)buf;
    (void)len;
    return 0;
}

static int64_t null_write(struct vnode *node, uint64_t offset, const char *buf, uint64_t len) {
    (void)node;
    (void)offset;
    (void)buf;
    return len;
}

static struct vnode *devfs_lookup(struct vnode *dir, const char *name) {
    return vfs_table_lookup(nodes, DEVFS_NODES, dir, name);
}

static struct vnode *devfs_readdir(struct vnode *dir, uint64_t index) {
    return vfs_table_child(nodes, DEVFS_NODES, dir, index);
}

static const struct vnode_ops dir_ops = {
    .lookup = devfs_lookup,
    .readdir = devfs_readdir,
};

static const struct vnode_ops console_ops = {
    .read = console_read,
    .write = console_write,
    .ioctl = console_ioctl,
    .poll = console_poll,
};

static const struct vnode_ops null_ops = {
    .read = null_read,
    .write = null_write,
};

// shortcut: tty is another name for the console because it is the only terminal, give each process its own once there are more
static struct vnode nodes[DEVFS_NODES] = {
    { .type = VFS_DIR, .ops = &dir_ops },
    { .name = "console", .type = VFS_FILE, .ops = &console_ops, .tty = true, .rdev = DEV(5, 1), .parent = &nodes[0] },
    { .name = "tty", .type = VFS_FILE, .ops = &console_ops, .tty = true, .rdev = DEV(5, 0), .parent = &nodes[0] },
    { .name = "null", .type = VFS_FILE, .ops = &null_ops, .rdev = DEV(1, 3), .parent = &nodes[0] },
};

struct vnode *devfs_root(void) {
    return &nodes[0];
}
