#include "cpu.h"

__attribute__((noreturn))
void khalt(void) {
    /* nmi can wake hlt */
    for (;;) {
        __asm__ volatile ("hlt");
    }
}

#define CR0_MP (1ull << 1)
#define CR0_EM (1ull << 2)
#define CR4_OSFXSR (1ull << 9)
#define CR4_OSXMMEXCPT (1ull << 10)

// userspace code like mlibc assumes sse like every x86_64 program
void cpu_enable_sse(void) {
    uint64_t cr0;
    uint64_t cr4;

    __asm__ volatile ("mov %%cr0, %0" : "=r"(cr0));
    cr0 = (cr0 & ~CR0_EM) | CR0_MP;
    __asm__ volatile ("mov %0, %%cr0" : : "r"(cr0));

    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= CR4_OSFXSR | CR4_OSXMMEXCPT;
    __asm__ volatile ("mov %0, %%cr4" : : "r"(cr4));
}

// the same state fninit and a reset mxcsr would give
void cpu_init_fpu_state(uint8_t *state) {
    for (int i = 0; i < FPU_STATE_SIZE; i++)
        state[i] = 0;
    *(uint16_t *)state = 0x037F;
    *(uint32_t *)(state + 24) = 0x1F80;
}
