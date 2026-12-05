#ifndef KERNEL_CPU_H
#define KERNEL_CPU_H

/* halts forever */
__attribute__((noreturn))
void khalt(void);

#include <stdint.h>

#define FPU_STATE_SIZE 512

void cpu_enable_sse(void);
void cpu_init_fpu_state(uint8_t *state);

#define MSR_FS_BASE 0xC0000100

static inline void wrmsr(uint32_t msr, uint64_t value) {
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)));
}

static inline uint64_t irq_save(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq\n pop %0\n cli" : "=r"(flags) : : "memory");
    return flags;
}

static inline void irq_restore(uint64_t flags) {
    if (flags & 0x200)
        __asm__ volatile ("sti" : : : "memory");
}

#endif /* KERNEL_CPU_H */
