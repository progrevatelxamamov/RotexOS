/*
 * RotexOS - Physical Memory Manager (PMM)
 *
 * Bitmap + page reference counter allocator over Limine's physical memory map.
 * Supports contiguous DMA allocations (including 32-bit <4GiB DMA constraints
 * for Windows 7 era EHCI, AC97, HDA, RTL8169, and AHCI controllers).
 */

#ifndef ROTEX_MM_PMM_H
#define ROTEX_MM_PMM_H

#include <rotex/types.h>

struct limine_memmap_response;

void        pmm_init(struct limine_memmap_response *memmap, uint64_t hhdm_offset);

phys_addr_t pmm_alloc_page(void);
phys_addr_t pmm_alloc_pages(size_t count);
phys_addr_t pmm_alloc_dma32_pages(size_t count);

void        pmm_free_page(phys_addr_t paddr);
void        pmm_free_pages(phys_addr_t paddr, size_t count);

void        pmm_ref_page(phys_addr_t paddr);
uint32_t    pmm_unref_page(phys_addr_t paddr);
uint32_t    pmm_get_refcount(phys_addr_t paddr);

uint64_t    pmm_total_bytes(void);
uint64_t    pmm_free_bytes(void);
uint64_t    pmm_used_bytes(void);

extern uint64_t g_hhdm_offset;

static inline void *phys_to_virt(phys_addr_t paddr) {
    return (void *)(paddr + g_hhdm_offset);
}

static inline phys_addr_t virt_to_phys_hhdm(const void *vaddr) {
    return (phys_addr_t)((uintptr_t)vaddr - g_hhdm_offset);
}

#endif /* ROTEX_MM_PMM_H */
