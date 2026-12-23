#include <stdint.h>

#include "tss.h"
#include "cpu.h"
#include "gdt.h"
#include "smp.h"

static struct tss tss[MAX_CPUS];
static uint8_t double_fault_stacks[MAX_CPUS][16384] __attribute__((aligned(16)));

// rsp0 is set by the scheduler before anything runs in user mode
void tss_init(int cpu) {
    tss[cpu].ist1 = (uint64_t)double_fault_stacks[cpu] + sizeof(double_fault_stacks[cpu]);
    tss[cpu].iopb = sizeof(struct tss);

    gdt_set_tss(cpu, (uint64_t)&tss[cpu], sizeof(struct tss) - 1);

    __asm__ volatile ("ltr %0" : : "r"((uint16_t)(TSS_SEG + cpu * 16)));
}

void tss_set_rsp0(uint64_t rsp0) {
    tss[cpu_id()].rsp0 = rsp0;
}
