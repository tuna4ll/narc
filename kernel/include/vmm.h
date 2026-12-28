#ifndef VMM_H
#define VMM_H

#include <stdint.h>
#include <stdbool.h>
#include "boot.h"

#define PTE_PRESENT (1ull << 0)
#define PTE_WRITE   (1ull << 1)
#define PTE_USER    (1ull << 2)
#define PTE_PWT     (1ull << 3)
#define PTE_PCD     (1ull << 4)
#define PTE_HUGE    (1ull << 7)
#define PTE_PAT     (1ull << 7)
// the page belongs to a memory object and not to the address space
#define PTE_SHARED  (1ull << 9)
#define PTE_NX      (1ull << 63)

#define USER_SPACE_END 0x800000000000ull

#define PTE_ADDR_MASK 0x000FFFFFFFFFF000ull

bool vmm_init(struct boot_info *boot);
uint64_t vmm_read_cr3(void);
void vmm_write_cr3(uint64_t cr3);
uint64_t vmm_virt_to_phys(uint64_t virt);
bool vmm_map_page(uint64_t virt, uint64_t phys, uint64_t flags);
uint64_t vmm_unmap_page(uint64_t virt);
uint64_t vmm_kernel_unmaps(void);
uint64_t vmm_unmap_page_in(uint64_t pml4, uint64_t virt);
bool vmm_map_page_in(uint64_t pml4, uint64_t virt, uint64_t phys, uint64_t flags);
// zero when the user could not touch the address itself
uint64_t vmm_user_phys(uint64_t pml4, uint64_t virt, bool write);
bool vmm_user_ok(uint64_t virt, uint64_t len, bool write);
void *vmm_phys_to_virt(uint64_t phys);
uint64_t vmm_kernel_space(void);
uint64_t vmm_new_address_space(void);
void vmm_free_address_space(uint64_t pml4);
uint64_t vmm_clone_space(uint64_t pml4);

#endif
