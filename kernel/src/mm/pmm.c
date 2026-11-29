/*
 * RotexOS - Physical Memory Manager (PMM)
 *
 * Manages physical page frames via a two-zone bitmap + atomic page refcount
 * table placed inside usable physical memory mapped via Limine's HHDM.
 *
 * Preserves compatibility with Windows 7-era systems (e.g. 2 GiB - 8 GiB DDR2/DDR3)
 * and modern 64+ GiB systems, while keeping a dedicated DMA32 search helper
 * (< 4 GiB) for 32-bit PCI bus-mastering hardware.
 */

#include <mm/pmm.h>
#include <rotex/string.h>
#include <rotex/sync.h>
#include <rotex/klog.h>
#include <limine.h>

uint64_t g_hhdm_offset = 0;

static spinlock_t g_pmm_lock = SPINLOCK_INIT;
static uint8_t   *g_bitmap = NULL;
static uint16_t  *g_refcounts = NULL;
static uint64_t   g_highest_page = 0;
static uint64_t   g_bitmap_bytes = 0;
static uint64_t   g_total_usable_pages = 0;
static uint64_t   g_free_pages = 0;
static uint64_t   g_last_alloc_idx = 0x100; /* Start above 1 MiB legacy ISA hole */

static inline bool bitmap_test(uint64_t page_idx) {
    return (g_bitmap[page_idx >> 3] & (1U << (page_idx & 7))) != 0;
}

static inline void bitmap_set(uint64_t page_idx) {
    g_bitmap[page_idx >> 3] |= (uint8_t)(1U << (page_idx & 7));
}

static inline void bitmap_clear(uint64_t page_idx) {
    g_bitmap[page_idx >> 3] &= (uint8_t)~(1U << (page_idx & 7));
}

void pmm_init(struct limine_memmap_response *memmap, uint64_t hhdm_offset) {
    if (!memmap || memmap->entry_count == 0) {
        kpanic("PMM: Limine memory map is missing");
    }

    g_hhdm_offset = hhdm_offset;
    uint64_t max_phys = 0;

    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry *e = memmap->entries[i];
        if (e->type == LIMINE_MEMMAP_USABLE ||
            e->type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE ||
            e->type == LIMINE_MEMMAP_EXECUTABLE_AND_MODULES ||
            e->type == LIMINE_MEMMAP_ACPI_RECLAIMABLE) {
            uint64_t top = e->base + e->length;
            if (top > max_phys) {
                max_phys = top;
            }
        }
    }

    g_highest_page = ALIGN_UP(max_phys, PAGE_SIZE) / PAGE_SIZE;
    g_bitmap_bytes = ALIGN_UP((g_highest_page + 7) / 8, PAGE_SIZE);
    uint64_t refcount_bytes = ALIGN_UP(g_highest_page * sizeof(uint16_t), PAGE_SIZE);
    uint64_t meta_total = g_bitmap_bytes + refcount_bytes;

    /* Find a usable region large enough to host bitmap + refcounts */
    phys_addr_t meta_phys = 0;
    bool found = false;
    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry *e = memmap->entries[i];
        if (e->type == LIMINE_MEMMAP_USABLE && e->base >= 0x100000ULL && e->length >= meta_total) {
            meta_phys = ALIGN_UP(e->base, PAGE_SIZE);
            if (meta_phys + meta_total <= e->base + e->length) {
                found = true;
                break;
            }
        }
    }
    if (!found) {
        kpanic("PMM: Unable to reserve %llu KiB for frame metadata",
               (unsigned long long)(meta_total / 1024));
    }

    g_bitmap = (uint8_t *)phys_to_virt(meta_phys);
    g_refcounts = (uint16_t *)phys_to_virt(meta_phys + g_bitmap_bytes);

    /* Mark all pages reserved (1) initially, refcount = 0 */
    memset(g_bitmap, 0xFF, g_bitmap_bytes);
    memset(g_refcounts, 0, refcount_bytes);

    /* Free usable physical pages above 1 MiB */
    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry *e = memmap->entries[i];
        if (e->type != LIMINE_MEMMAP_USABLE) {
            continue;
        }
        uint64_t base = ALIGN_UP(e->base, PAGE_SIZE);
        uint64_t end  = ALIGN_DOWN(e->base + e->length, PAGE_SIZE);
        if (end <= base) continue;

        for (uint64_t p = base; p < end; p += PAGE_SIZE) {
            if (p < 0x100000ULL) {
                /* Keep low 1 MiB reserved for BIOS/ACPI/SMP real-mode safety */
                continue;
            }
            if (p >= meta_phys && p < meta_phys + meta_total) {
                continue;
            }
            uint64_t idx = p / PAGE_SIZE;
            if (idx < g_highest_page && bitmap_test(idx)) {
                bitmap_clear(idx);
                g_total_usable_pages++;
                g_free_pages++;
            }
        }
    }

    klog(KLOG_INFO, "pmm",
         "Initialized: %llu MiB usable (%llu free pages), HHDM @ %p",
         (unsigned long long)((g_total_usable_pages * PAGE_SIZE) / (1024 * 1024)),
         (unsigned long long)g_free_pages,
         (void *)g_hhdm_offset);
}

static phys_addr_t pmm_alloc_range_locked(size_t count, uint64_t start_idx, uint64_t limit_idx) {
    if (count == 0 || g_free_pages < count) {
        return 0;
    }
    if (limit_idx > g_highest_page) {
        limit_idx = g_highest_page;
    }

    uint64_t run = 0;
    uint64_t run_start = start_idx;

    for (uint64_t i = start_idx; i < limit_idx; i++) {
        /* Fast skip completely full 64-page bitmap words */
        if (run == 0 && (i & 63) == 0 && i + 64 <= limit_idx) {
            uint64_t word = *(const uint64_t *)&g_bitmap[i >> 3];
            if (word == UINT64_MAX) {
                i += 63;
                continue;
            }
        }

        if (!bitmap_test(i)) {
            if (run == 0) run_start = i;
            run++;
            if (run == count) {
                for (uint64_t j = 0; j < count; j++) {
                    bitmap_set(run_start + j);
                    g_refcounts[run_start + j] = 1;
                }
                g_free_pages -= count;
                return run_start * PAGE_SIZE;
            }
        } else {
            run = 0;
        }
    }
    return 0;
}

phys_addr_t pmm_alloc_pages(size_t count) {
    uint64_t flags = spin_lock_irqsave(&g_pmm_lock);
    phys_addr_t paddr = pmm_alloc_range_locked(count, g_last_alloc_idx, g_highest_page);
    if (!paddr && g_last_alloc_idx > 0x100) {
        paddr = pmm_alloc_range_locked(count, 0x100, g_last_alloc_idx + count);
    }
    if (paddr) {
        g_last_alloc_idx = (paddr / PAGE_SIZE) + count;
        if (g_last_alloc_idx >= g_highest_page) {
            g_last_alloc_idx = 0x100;
        }
    }
    spin_unlock_irqrestore(&g_pmm_lock, flags);

    if (paddr) {
        memset(phys_to_virt(paddr), 0, count * PAGE_SIZE);
    }
    return paddr;
}

phys_addr_t pmm_alloc_page(void) {
    return pmm_alloc_pages(1);
}

phys_addr_t pmm_alloc_dma32_pages(size_t count) {
    uint64_t dma32_limit = (4ULL * 1024ULL * 1024ULL * 1024ULL) / PAGE_SIZE;
    uint64_t flags = spin_lock_irqsave(&g_pmm_lock);
    phys_addr_t paddr = pmm_alloc_range_locked(count, 0x100, MIN(dma32_limit, g_highest_page));
    spin_unlock_irqrestore(&g_pmm_lock, flags);

    if (paddr) {
        memset(phys_to_virt(paddr), 0, count * PAGE_SIZE);
    }
    return paddr;
}

void pmm_ref_page(phys_addr_t paddr) {
    uint64_t idx = paddr / PAGE_SIZE;
    if (idx == 0 || idx >= g_highest_page) return;
    uint64_t flags = spin_lock_irqsave(&g_pmm_lock);
    if (g_refcounts[idx] < UINT16_MAX) {
        g_refcounts[idx]++;
    }
    spin_unlock_irqrestore(&g_pmm_lock, flags);
}

uint32_t pmm_unref_page(phys_addr_t paddr) {
    uint64_t idx = paddr / PAGE_SIZE;
    if (idx < 0x100 || idx >= g_highest_page) return 0;

    uint64_t flags = spin_lock_irqsave(&g_pmm_lock);
    uint32_t remaining = 0;
    if (g_refcounts[idx] > 0) {
        g_refcounts[idx]--;
        remaining = g_refcounts[idx];
        if (remaining == 0 && bitmap_test(idx)) {
            bitmap_clear(idx);
            g_free_pages++;
            if (idx < g_last_alloc_idx) {
                g_last_alloc_idx = idx;
            }
        }
    }
    spin_unlock_irqrestore(&g_pmm_lock, flags);
    return remaining;
}

uint32_t pmm_get_refcount(phys_addr_t paddr) {
    uint64_t idx = paddr / PAGE_SIZE;
    if (idx == 0 || idx >= g_highest_page) return 1;
    uint64_t flags = spin_lock_irqsave(&g_pmm_lock);
    uint32_t rc = g_refcounts[idx];
    spin_unlock_irqrestore(&g_pmm_lock, flags);
    return rc;
}

void pmm_free_page(phys_addr_t paddr) {
    (void)pmm_unref_page(paddr);
}

void pmm_free_pages(phys_addr_t paddr, size_t count) {
    for (size_t i = 0; i < count; i++) {
        pmm_free_page(paddr + i * PAGE_SIZE);
    }
}

uint64_t pmm_total_bytes(void) {
    return g_total_usable_pages * PAGE_SIZE;
}

uint64_t pmm_free_bytes(void) {
    return g_free_pages * PAGE_SIZE;
}

uint64_t pmm_used_bytes(void) {
    uint64_t used = (g_total_usable_pages >= g_free_pages)
                  ? (g_total_usable_pages - g_free_pages)
                  : 0;
    return used * PAGE_SIZE;
}
