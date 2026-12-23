#ifndef KERNEL_SELFTEST_H
#define KERNEL_SELFTEST_H

#include "boot.h"

void selftest_run(const struct boot_info *boot);
void selftest_finish(int status);

#endif
