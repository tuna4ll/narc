#include <stdbool.h>
#include <stdint.h>

#include "smp.h"
#include "boot.h"
#include "cpu.h"
#include "gdt.h"
#include "idt.h"
#include "kernel.h"
#include "kprint.h"
#include "process.h"
#include "tss.h"
#include "vmm.h"

#define MSR_APIC_BASE 0x1B
#define APIC_BASE_MASK 0x000FFFFFFFFFF000ull

#define LAPIC_ID         0x020
#define LAPIC_TPR        0x080
#define LAPIC_EOI        0x0B0
#define LAPIC_SVR        0x0F0
#define LAPIC_ICR_LOW    0x300
#define LAPIC_ICR_HIGH   0x310
#define LAPIC_LVT_TIMER  0x320
#define LAPIC_LVT_LINT0  0x350
#define LAPIC_TIMER_INIT 0x380
#define LAPIC_TIMER_NOW  0x390
#define LAPIC_TIMER_DIV  0x3E0

#define SVR_ENABLE     (1u << 8)
#define LVT_MASKED     (1u << 16)
#define LVT_PERIODIC   (1u << 17)
#define LVT_EXTINT     (7u << 8)
#define ICR_ASSERT     (1u << 14)
#define TIMER_DIV_16   3
#define CALIBRATE_TICKS 5
#define START_TIMEOUT_TICKS 100

static volatile uint8_t *lapic;
static uint32_t timer_count;
static uint32_t lapic_ids[MAX_CPUS];
static int online = 1;

// tickets keep the cpus in order so none of them starves
static uint32_t next_ticket;
static uint32_t now_serving;
static int lock_owner = -1;
static int lock_depth;
static uint64_t seen_unmaps[MAX_CPUS];

void kernel_lock(void) {
    int cpu = cpu_id();
    if (__atomic_load_n(&lock_owner, __ATOMIC_RELAXED) == cpu) {
        lock_depth++;
        return;
    }

    uint32_t ticket = __atomic_fetch_add(&next_ticket, 1, __ATOMIC_RELAXED);
    while (__atomic_load_n(&now_serving, __ATOMIC_ACQUIRE) != ticket)
        __asm__ volatile ("pause");
    __atomic_store_n(&lock_owner, cpu, __ATOMIC_RELAXED);
    lock_depth = 1;

    // kernel memory is only touched under the lock so stale entries can wait until here
    if (seen_unmaps[cpu] != vmm_kernel_unmaps()) {
        seen_unmaps[cpu] = vmm_kernel_unmaps();
        vmm_write_cr3(vmm_read_cr3());
    }
}

__attribute__((used))
void kernel_unlock(void) {
    if (--lock_depth > 0)
        return;
    __atomic_store_n(&lock_owner, -1, __ATOMIC_RELAXED);
    __atomic_store_n(&now_serving, now_serving + 1, __ATOMIC_RELEASE);
}

static uint32_t lapic_read(uint32_t reg) {
    return *(volatile uint32_t *)(lapic + reg);
}

static void lapic_write(uint32_t reg, uint32_t value) {
    *(volatile uint32_t *)(lapic + reg) = value;
}

void lapic_eoi(void) {
    lapic_write(LAPIC_EOI, 0);
}

void smp_kick(int cpu) {
    lapic_write(LAPIC_ICR_HIGH, lapic_ids[cpu] << 24);
    lapic_write(LAPIC_ICR_LOW, ICR_ASSERT | VECTOR_KICK);
}

// the pic stays wired to the first cpu only
static void lapic_enable(int cpu) {
    lapic_ids[cpu] = lapic_read(LAPIC_ID) >> 24;
    lapic_write(LAPIC_TPR, 0);
    lapic_write(LAPIC_LVT_LINT0, cpu == 0 ? LVT_EXTINT : LVT_MASKED);
    lapic_write(LAPIC_SVR, SVR_ENABLE | VECTOR_SPURIOUS);
}

static void wait_tick(uint64_t count) {
    uint64_t end = timer_get_ticks() + count;
    while (timer_get_ticks() < end)
        __asm__ volatile ("hlt");
}

static void calibrate_timer(void) {
    lapic_write(LAPIC_TIMER_DIV, TIMER_DIV_16);
    lapic_write(LAPIC_LVT_TIMER, LVT_MASKED);
    wait_tick(1);
    lapic_write(LAPIC_TIMER_INIT, UINT32_MAX);
    wait_tick(CALIBRATE_TICKS);
    timer_count = (UINT32_MAX - lapic_read(LAPIC_TIMER_NOW)) / CALIBRATE_TICKS;
    lapic_write(LAPIC_TIMER_INIT, 0);
}

__attribute__((noreturn))
static void ap_main(int cpu) {
    vmm_write_cr3(vmm_kernel_space());
    gdt_load();
    tss_init(cpu);
    cpu_enable_sse();
    idt_load();

    lapic_enable(cpu);
    lapic_write(LAPIC_TIMER_DIV, TIMER_DIV_16);
    lapic_write(LAPIC_LVT_TIMER, LVT_PERIODIC | VECTOR_LAPIC_TIMER);
    lapic_write(LAPIC_TIMER_INIT, timer_count);
    __atomic_fetch_add(&online, 1, __ATOMIC_RELEASE);

    kernel_lock();
    scheduler_enter();
}

// returns with the lock held so the others wait until the first cpu enters the scheduler
void smp_start(uint64_t cpu_count) {
    uint64_t flags = irq_save();
    kernel_lock();
    irq_restore(flags);

    uint64_t phys = rdmsr(MSR_APIC_BASE) & APIC_BASE_MASK;
    lapic = vmm_phys_to_virt(phys);
    if (!vmm_map_page((uint64_t)lapic, phys, PTE_WRITE | PTE_NX | PTE_PWT | PTE_PCD))
        panic("lapic map failed");

    int count = cpu_count < MAX_CPUS ? cpu_count : MAX_CPUS;
    lapic_enable(0);
    if (count > 1) {
        calibrate_timer();
        boot_start_cpus(count, ap_main);
        uint64_t end = timer_get_ticks() + START_TIMEOUT_TICKS;
        while (__atomic_load_n(&online, __ATOMIC_ACQUIRE) < count && timer_get_ticks() < end)
            __asm__ volatile ("hlt");
    }
    kprint("smp: %d of %lu cpus online\n", __atomic_load_n(&online, __ATOMIC_ACQUIRE), cpu_count);
}
