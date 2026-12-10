#ifndef PIPE_H
#define PIPE_H

#include <stdbool.h>

#include "vfs.h"

bool pipe_create(struct vnode **read_end, struct vnode **write_end);

#endif
