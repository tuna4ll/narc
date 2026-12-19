#ifndef KERNEL_TTY_H
#define KERNEL_TTY_H

#include <stdint.h>

void tty_input(char c);
int64_t tty_read(char *buf, uint64_t len);
int64_t tty_ioctl(uint64_t request, uint64_t arg);
int tty_poll(void);

#endif
