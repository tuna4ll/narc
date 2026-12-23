#ifndef SMP_H
#define SMP_H

#include <stdint.h>

#define MAX_CPUS 16

#define VECTOR_LAPIC_TIMER 0x40
#define VECTOR_KICK        0x41
#define VECTOR_SPURIOUS    0xFF

// interrupts must be off around both
void kernel_lock(void);
void kernel_unlock(void);

void smp_start(uint64_t cpu_count);
void smp_kick(int cpu);
void lapic_eoi(void);

#endif
