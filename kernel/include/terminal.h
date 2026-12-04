#ifndef KERNEL_TERMINAL_H
#define KERNEL_TERMINAL_H

#include <stdint.h>

#include "boot.h"

void terminal_init(const struct boot_framebuffer *fb);

void terminal_putchar(char c);

void terminal_size(uint64_t *cols, uint64_t *rows);

#endif /* KERNEL_TERMINAL_H */
