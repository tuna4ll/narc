#ifdef SELFTEST

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "selftest.h"
#include "kprint.h"
#include "io.h"
#include "idt.h"
#include "pmm.h"
#include "vmm.h"
#include "heap.h"
#include "rtc.h"
#include "random.h"
#include "process.h"

// qemu isa-debug-exit turns the value v into the exit code v * 2 + 1
#define DEBUG_EXIT_PORT 0xF4
#define SLOTS 256

void kmain(void);

static int passed;
static int failed;
static int not_heap;
static char *slot_ptr[SLOTS];
static size_t slot_size[SLOTS];

static void check(const char *name, bool ok) {
    kprint("selftest: %s %s\n", name, ok ? "ok" : "FAILED");
    if (ok)
        passed++;
    else
        failed++;
}

static void fill(int i) {
    for (size_t j = 0; j < slot_size[i]; j++)
        slot_ptr[i][j] = (char)(i + j);
}

static bool verify(int i) {
    for (size_t j = 0; j < slot_size[i]; j++)
        if (slot_ptr[i][j] != (char)(i + j))
            return false;
    return true;
}

static bool heap_stress(int rounds) {
    for (int r = 0; r < rounds; r++) {
        int i = krand() % SLOTS;
        size_t size = 1 + krand() % 4096;
        if (krand() % 50 == 0)
            size = 1 + krand() % (256 * 1024);

        if (slot_ptr[i] == NULL) {
            slot_ptr[i] = kmalloc(size);
            if (!slot_ptr[i])
                return false;
            slot_size[i] = size;
            fill(i);
        } else if (krand() % 3 == 0) {
            if (!verify(i))
                return false;
            size_t keep = slot_size[i] < size ? slot_size[i] : size;
            slot_ptr[i] = krealloc(slot_ptr[i], size);
            if (!slot_ptr[i])
                return false;
            slot_size[i] = keep;
            if (!verify(i))
                return false;
            slot_size[i] = size;
            fill(i);
        } else {
            if (!verify(i))
                return false;
            kfree(slot_ptr[i]);
            slot_ptr[i] = NULL;
        }

        if (r % 1000 == 0 && !heap_check())
            return false;
    }

    for (int i = 0; i < SLOTS; i++) {
        if (slot_ptr[i]) {
            if (!verify(i))
                return false;
            kfree(slot_ptr[i]);
            slot_ptr[i] = NULL;
        }
    }
    return heap_check();
}

static void test_cpu(void) {
    __asm__ volatile ("int3");
    check("int3 returns", true);
}

static void test_pmm(const struct boot_info *boot) {
    uint64_t page = pmm_alloc_page();
    check("pmm alloc", page != 0);
    if (page == 0)
        return;

    volatile uint8_t *memory = (volatile uint8_t *)(uintptr_t)(page + boot->hhdm_offset);
    memory[0] = 42;
    check("pmm read write", memory[0] == 42);
    pmm_free_page(page);
}

static void test_vmm(const struct boot_info *boot) {
    uint64_t kmain_virt = (uint64_t)&kmain;
    check("vmm kernel walk", vmm_virt_to_phys(kmain_virt) == kmain_virt - boot->kernel_virt_base + boot->kernel_phys_base);

    uint64_t virt = 0xFFFF900000000000;
    uint64_t free_before = pmm_get_free_pages();
    uint64_t phys = pmm_alloc_page();

    if (phys == 0 || !vmm_map_page(virt, phys, PTE_WRITE)) {
        check("vmm map", false);
        return;
    }
    check("vmm map", vmm_virt_to_phys(virt) == phys);

    *(volatile uint32_t *)virt = 0x4E415243;
    check("vmm same page through hhdm", *(volatile uint32_t *)(phys + boot->hhdm_offset) == 0x4E415243);

    pmm_free_page(vmm_unmap_page(virt));
    check("vmm unmap", vmm_virt_to_phys(virt) == 0);
    check("vmm no leak", pmm_get_free_pages() == free_before);
}

static void test_heap(void) {
    char *a = kmalloc(100);
    char *b = kmalloc(200);
    char *c = kmalloc(5000);

    kfree(b);
    char *d = kmalloc(150);
    check("heap reuses a freed block", d == b);

    char *p[10];
    for (int i = 0; i < 10; i++)
        p[i] = kmalloc(1000);
    for (int i = 0; i < 10; i++)
        kfree(p[i]);
    char *big = kmalloc(9000);
    check("heap merges freed blocks", big == p[0]);

    char *r = kmalloc(16);
    for (int i = 0; i < 16; i++)
        r[i] = 'A' + i;
    r = krealloc(r, 20000);
    bool same = r != NULL;
    for (int i = 0; same && i < 16; i++)
        if (r[i] != 'A' + i)
            same = false;
    check("krealloc keeps data", same);

    uint32_t *z = kcalloc(1000, sizeof(uint32_t));
    bool zero = z != NULL;
    for (int i = 0; zero && i < 1000; i++)
        if (z[i] != 0)
            zero = false;
    check("kcalloc zeroes", zero);

    kfree(z);
    kfree(z);
    kfree((void *)0xFFFFC00000000123);
    kfree(&not_heap);
    check("heap survives bad frees", heap_check());

    kfree(r);
    kfree(big);
    kfree(a);
    kfree(c);
    kfree(d);

    struct heap_stats before, after;
    heap_get_stats(&before);
    check("heap stress 20000 rounds", heap_stress(20000));
    heap_get_stats(&after);
    check("heap stress frees everything", after.used == before.used);
}

static void test_rtc(void) {
    struct rtc_time t1, t2;
    rtc_read(&t1);

    uint64_t end = timer_get_ticks() + 1500 / MS_PER_TICK;
    while (timer_get_ticks() < end)
        __asm__ volatile ("hlt");
    rtc_read(&t2);

    uint32_t s1 = t1.hour * 3600 + t1.minute * 60 + t1.second;
    uint32_t s2 = t2.hour * 3600 + t2.minute * 60 + t2.second;
    uint32_t elapsed = (s2 + 86400 - s1) % 86400;
    check("rtc ticks with the pit", rtc_valid(&t1) && rtc_valid(&t2) && (elapsed == 1 || elapsed == 2));
}

static void test_elf(void) {
    static const uint8_t bad_elf[64];
    check("elf rejects a bad image", process_create("bad", bad_elf, sizeof(bad_elf)) == NULL);
}

void selftest_run(const struct boot_info *boot) {
    test_cpu();
    test_pmm(boot);
    test_vmm(boot);
    test_heap();
    test_rtc();
    test_elf();

    kprint("selftest: %d passed %d failed\n", passed, failed);
    if (failed)
        outb(DEBUG_EXIT_PORT, 1);
}

// the userspace half runs as init and its exit ends the test
void selftest_finish(int status) {
    kprint("selftest: userspace %s\n", status == 0 ? "ok" : "FAILED");
    outb(DEBUG_EXIT_PORT, status != 0);
}

#endif
