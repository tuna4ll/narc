#include "pit.h"
#include "io.h"
#include "idt.h"

#define PIT_CHANNEL0 0x40
#define PIT_COMMAND  0x43
#define PIT_BASE_FREQ 1193182
#define PIC1_COMMAND 0x20
#define PIC_READ_IRR 0x0A

static uint32_t pit_divisor;

void pit_init(uint32_t frequency) {
    if (frequency < 19 || frequency > PIT_BASE_FREQ)
        return;

    uint32_t divisor = PIT_BASE_FREQ / frequency;

    if (divisor == 0 || divisor > 65535)
        return;

    outb(PIT_COMMAND, 0x36);

    outb(PIT_CHANNEL0, divisor & 0xFF);
    outb(PIT_CHANNEL0, (divisor >> 8) & 0xFF);
    pit_divisor = divisor;
}

// the count inside the current tick gives sub tick time and a pending irq0 means a tick not counted yet
uint64_t pit_uptime_us(void) {
    if (pit_divisor == 0)
        return 0;

    uint64_t flags;
    __asm__ volatile ("pushfq\n pop %0\n cli" : "=r"(flags) : : "memory");

    uint64_t ticks = timer_get_ticks();
    outb(PIT_COMMAND, 0x00);
    uint32_t count = inb(PIT_CHANNEL0);
    count |= (uint32_t)inb(PIT_CHANNEL0) << 8;
    outb(PIC1_COMMAND, PIC_READ_IRR);
    if (inb(PIC1_COMMAND) & 1)
        ticks++;

    if (flags & 0x200)
        __asm__ volatile ("sti" : : : "memory");

    uint64_t elapsed = pit_divisor - (count < pit_divisor ? count : pit_divisor);
    return ticks * MS_PER_TICK * 1000 + elapsed * 1000000 / PIT_BASE_FREQ;
}