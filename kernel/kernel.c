#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cpu.h"
#include "serial.h"
#include "terminal.h"
#include "kprint.h"
#include "pit.h"
#include "idt.h"
#include "pic.h"
#include "pmm.h"
#include "boot.h"
#include "vmm.h"
#include "heap.h"
#include "gdt.h"
#include "tss.h"
#include "kernel.h"
#include "process.h"
#include "random.h"
#include "initramfs.h"
#include "vfs.h"
#include "devfs.h"
#include "rtc.h"
#include "selftest.h"
#include "smp.h"

#ifdef SELFTEST
#define INIT_PATH "/bin/smptest"
#else
#define INIT_PATH "/bin/init"
#endif

void kmain(void) {
    serial_init();

    kprint("narc %s x86_64 (gcc %s)\n", NARC_RELEASE, __VERSION__);
    uint32_t seed = krand_seed();
    kprint("random: %s seed 0x%x\n", krand_hardware() ? "rdrand" : "xorshift", seed);

    struct boot_info boot;
    if (!boot_init(&boot))
        panic("boot_init failed");

    gdt_init();
    tss_init(0);
    cpu_enable_sse();
    idt_init();
    pic_remap();
    pit_init(1000 / MS_PER_TICK);
    pic_clear_mask(0);
    pic_clear_mask(1);
    __asm__ volatile ("sti");
    kprint("pit: %d hz\n", 1000 / MS_PER_TICK);

    if (!pmm_init(boot.memmap, boot.memmap_count, boot.hhdm_offset))
        panic("pmm_init failed");
    kprint("pmm: %lu MiB usable %lu MiB free\n", pmm_get_usable_bytes() >> 20, (pmm_get_free_pages() * PAGE_SIZE) >> 20);

    uint64_t free_before = pmm_get_free_pages();
    if (!vmm_init(&boot))
        panic("vmm_init failed");
    kprint("vmm: kernel space ready with %lu page table pages\n", free_before - pmm_get_free_pages());

    if (!heap_init())
        panic("heap_init failed");

    terminal_init(&boot.framebuffer);
    kprint("fb: %lux%lu %ubpp\n", boot.framebuffer.width, boot.framebuffer.height, boot.framebuffer.bpp);

    struct rtc_time now;
    rtc_read(&now);
    if (rtc_valid(&now))
        kprint("rtc: %04u-%02u-%02u %02u:%02u:%02u\n", now.year, now.month, now.day, now.hour, now.minute, now.second);
    else
        kprint("rtc: invalid time\n");

    initramfs_init(boot.initramfs, boot.initramfs_size);
    if (!vfs_mount("/", initramfs_root()) || !vfs_mount("/dev", devfs_root()))
        panic("vfs mount failed");
    kprint("vfs: initramfs %lu KiB on / devfs on /dev\n", boot.initramfs_size >> 10);

#ifdef SELFTEST
    selftest_run(&boot);
#endif

    smp_start(boot.cpu_count);

    if (process_spawn(INIT_PATH) < 0)
        kprint("init: could not start %s\n", INIT_PATH);

    scheduler_start();
}

void kernel_idle(void) {
    __asm__ volatile ("sti");

    for (;;)
        __asm__ volatile ("hlt");
}
