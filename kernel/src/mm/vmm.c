/*
 * RotexOS - 4-Level x86_64 Virtual Memory Manager (VMM) & Shared Ring-3 Pot
 *
 * Implements:
 *   1. Boot PML4 cloning + permanent higher-half kernel tables (`PML4[256..511]`)
 *   2. Shared Ring-3 Pot (`PML4[255]`: `0x00007F8000000000 .. 0x00007FFFFFFFFFFF`):
 *      A single shared PDPT installed at index 255 of EVERY address space so that
 *      all `.sys` drivers, device MMIO windows, shared DMA rings, and Wayland SHM
 *      segments live in a unified Ring-3 cauldron ("всё в одном котле ring 3")!
 *   3. PAT configuration (WB, WT, UC-, UC, WC) for high-FPS Wayland/DRM blitting.
 *   4. Copy-on-Write (`PTE_COW`) & demand-paged anonymous/file-backed VMAs.
 */

#include <mm/vmm.h>
#include <mm/pmm.h>
#include <mm/heap.h>
#include <fs/vfs.h>
#include <sched/sched.h>
#include <arch/x86_64/cpu.h>
#include <arch/x86_64/smp.h>
#include <rotex/string.h>
#include <rotex/klog.h>

address_space_t g_kernel_aspace;

/* Shared Ring-3 Pot PDPT physical address (installed in PML4[255] everywhere) */
static phys_addr_t g_ring3_pot_pdpt_phys = 0;
static spinlock_t  g_ring3_pot_lock = SPINLOCK_INIT;
static virt_addr_t g_ring3_sys_cursor  = RING3_POT_SYS_BASE;
static virt_addr_t g_ring3_mmio_cursor = RING3_POT_MMIO_BASE;
static virt_addr_t g_ring3_dma_cursor  = RING3_POT_DMA_BASE;

/* Kernel dynamic MMIO virtual window above HHDM (0xFFFFE00000000000+) */
#define KERNEL_MMIO_VA_BASE 0xFFFFE00000000000ULL
static virt_addr_t g_kernel_mmio_cursor = KERNEL_MMIO_VA_BASE;
static spinlock_t  g_kernel_mmio_lock = SPINLOCK_INIT;

static inline size_t pml4_index(virt_addr_t va) { return (va >> 39) & 0x1FF; }
static inline size_t pdpt_index(virt_addr_t va) { return (va >> 30) & 0x1FF; }
static inline size_t pd_index(virt_addr_t va)   { return (va >> 21) & 0x1FF; }
static inline size_t pt_index(virt_addr_t va)   { return (va >> 12) & 0x1FF; }

/* Configure PAT4 = Write-Combining (0x01) while keeping PAT0..3 standard */
static void pat_init_cpu(void) {
    /*
     * PA0 = 06 (WB), PA1 = 04 (WT), PA2 = 07 (UC-), PA3 = 00 (UC)
     * PA4 = 01 (WC), PA5 = 04 (WT), PA6 = 07 (UC-), PA7 = 00 (UC)
     */
    uint64_t pat = 0x0007040100070406ULL;
    wrmsr(MSR_PAT, pat);
}

void vmm_init(void) {
    pat_init_cpu();

    /* Read Limine's active PML4 so we inherit HHDM and kernel higher-half mappings */
    phys_addr_t boot_cr3 = read_cr3() & PTE_ADDR_MASK;
    uint64_t *boot_pml4 = (uint64_t *)phys_to_virt(boot_cr3);

    phys_addr_t kpml4_phys = pmm_alloc_page();
    if (!kpml4_phys) kpanic("VMM: Out of memory allocating kernel PML4");
    uint64_t *kpml4 = (uint64_t *)phys_to_virt(kpml4_phys);
    memset(kpml4, 0, PAGE_SIZE);

    /* Ensure all higher-half PML4 entries (256..511) have pre-allocated PDPTs
     * so future kernel MMIO mappings propagate across all user address spaces! */
    for (size_t i = 256; i < 512; i++) {
        if (boot_pml4[i] & PTE_PRESENT) {
            kpml4[i] = boot_pml4[i];
        } else {
            phys_addr_t pdpt = pmm_alloc_page();
            if (!pdpt) kpanic("VMM: Out of memory pre-allocating kernel PDPT");
            kpml4[i] = pdpt | PTE_PRESENT | PTE_WRITABLE;
        }
    }

    /* Allocate the globally shared Ring-3 Pot PDPT at PML4[255] */
    g_ring3_pot_pdpt_phys = pmm_alloc_page();
    if (!g_ring3_pot_pdpt_phys) kpanic("VMM: Out of memory for Ring-3 Pot PDPT");
    kpml4[RING3_POT_PML4_IDX] = g_ring3_pot_pdpt_phys | PTE_PRESENT | PTE_WRITABLE | PTE_USER;

    g_kernel_aspace.pml4_phys = kpml4_phys;
    g_kernel_aspace.pml4_virt = kpml4;
    spinlock_init(&g_kernel_aspace.lock);
    list_init(&g_kernel_aspace.vma_list);
    g_kernel_aspace.brk_start = 0;
    g_kernel_aspace.brk_current = 0;
    g_kernel_aspace.mmap_cursor = USER_MMAP_BASE;
    g_kernel_aspace.refcount = 1;

    write_cr3(kpml4_phys);

    klog(KLOG_INFO, "vmm",
         "4-level paging online (CR3=%#llx), Shared Ring-3 Pot @ [%p..%p)",
         (unsigned long long)kpml4_phys,
         (void *)RING3_POT_BASE,
         (void *)RING3_POT_END);
}

address_space_t *vmm_create_address_space(void) {
    address_space_t *as = kzalloc(sizeof(address_space_t));
    if (!as) return NULL;

    phys_addr_t pml4_phys = pmm_alloc_page();
    if (!pml4_phys) {
        kfree(as);
        return NULL;
    }

    uint64_t *pml4 = (uint64_t *)phys_to_virt(pml4_phys);
    memset(pml4, 0, PAGE_SIZE);

    /* Share kernel higher-half [256..511] and Shared Ring-3 Pot [255] */
    for (size_t i = 256; i < 512; i++) {
        pml4[i] = g_kernel_aspace.pml4_virt[i];
    }
    pml4[RING3_POT_PML4_IDX] = g_ring3_pot_pdpt_phys | PTE_PRESENT | PTE_WRITABLE | PTE_USER;

    as->pml4_phys = pml4_phys;
    as->pml4_virt = pml4;
    spinlock_init(&as->lock);
    list_init(&as->vma_list);
    as->brk_start = 0x0000555556000000ULL;
    as->brk_current = as->brk_start;
    as->mmap_cursor = USER_MMAP_BASE;
    as->refcount = 1;
    return as;
}

void vmm_retain_address_space(address_space_t *as) {
    if (!as || as == &g_kernel_aspace) return;
    __atomic_add_fetch(&as->refcount, 1, __ATOMIC_SEQ_CST);
}

static void free_user_page_tables(uint64_t *pml4) {
    /* Only tear down private user PML4 entries [0..254]; NEVER touch [255..511]! */
    for (size_t i4 = 0; i4 < RING3_POT_PML4_IDX; i4++) {
        if (!(pml4[i4] & PTE_PRESENT)) continue;
        phys_addr_t pdpt_pa = pml4[i4] & PTE_ADDR_MASK;
        uint64_t *pdpt = (uint64_t *)phys_to_virt(pdpt_pa);

        for (size_t i3 = 0; i3 < 512; i3++) {
            if (!(pdpt[i3] & PTE_PRESENT) || (pdpt[i3] & PTE_HUGE)) continue;
            phys_addr_t pd_pa = pdpt[i3] & PTE_ADDR_MASK;
            uint64_t *pd = (uint64_t *)phys_to_virt(pd_pa);

            for (size_t i2 = 0; i2 < 512; i2++) {
                if (!(pd[i2] & PTE_PRESENT) || (pd[i2] & PTE_HUGE)) continue;
                phys_addr_t pt_pa = pd[i2] & PTE_ADDR_MASK;
                uint64_t *pt = (uint64_t *)phys_to_virt(pt_pa);

                for (size_t i1 = 0; i1 < 512; i1++) {
                    uint64_t pte = pt[i1];
                    if ((pte & PTE_PRESENT) && !(pte & PTE_MMIO)) {
                        pmm_unref_page(pte & PTE_ADDR_MASK);
                    }
                }
                pmm_free_page(pt_pa);
            }
            pmm_free_page(pd_pa);
        }
        pmm_free_page(pdpt_pa);
    }
}

void vmm_destroy_address_space(address_space_t *as) {
    if (!as || as == &g_kernel_aspace) return;
    if (__atomic_sub_fetch(&as->refcount, 1, __ATOMIC_SEQ_CST) != 0) {
        return;
    }

    struct vm_area *vma, *tmp;
    list_for_each_entry_safe(vma, tmp, &as->vma_list, node) {
        list_del(&vma->node);
        kfree(vma);
    }

    free_user_page_tables(as->pml4_virt);
    pmm_free_page(as->pml4_phys);
    kfree(as);
}

void vmm_switch_address_space(address_space_t *as) {
    if (!as) as = &g_kernel_aspace;
    uint64_t cur_cr3 = read_cr3() & PTE_ADDR_MASK;
    if (cur_cr3 != as->pml4_phys) {
        write_cr3(as->pml4_phys);
    }
}

uint64_t *vmm_get_pte(address_space_t *as, virt_addr_t vaddr, bool allocate) {
    uint64_t *pml4 = as->pml4_virt;
    uint64_t inter_flags = PTE_PRESENT | PTE_WRITABLE;
    if (vaddr < 0x0000800000000000ULL) {
        inter_flags |= PTE_USER;
    }

    size_t i4 = pml4_index(vaddr);
    if (!(pml4[i4] & PTE_PRESENT)) {
        if (!allocate) return NULL;
        phys_addr_t pa = pmm_alloc_page();
        if (!pa) return NULL;
        pml4[i4] = pa | inter_flags;
    }

    uint64_t *pdpt = (uint64_t *)phys_to_virt(pml4[i4] & PTE_ADDR_MASK);
    size_t i3 = pdpt_index(vaddr);
    if (pdpt[i3] & PTE_HUGE) return NULL;
    if (!(pdpt[i3] & PTE_PRESENT)) {
        if (!allocate) return NULL;
        phys_addr_t pa = pmm_alloc_page();
        if (!pa) return NULL;
        pdpt[i3] = pa | inter_flags;
    }

    uint64_t *pd = (uint64_t *)phys_to_virt(pdpt[i3] & PTE_ADDR_MASK);
    size_t i2 = pd_index(vaddr);
    if (pd[i2] & PTE_HUGE) return NULL;
    if (!(pd[i2] & PTE_PRESENT)) {
        if (!allocate) return NULL;
        phys_addr_t pa = pmm_alloc_page();
        if (!pa) return NULL;
        pd[i2] = pa | inter_flags;
    }

    uint64_t *pt = (uint64_t *)phys_to_virt(pd[i2] & PTE_ADDR_MASK);
    return &pt[pt_index(vaddr)];
}

static uint64_t cache_mode_to_pte_bits(int cache_mode) {
    switch (cache_mode) {
        case VMM_CACHE_UC: return PTE_PCD | PTE_PWT; /* PA3 = UC */
        case VMM_CACHE_WC: return PTE_PAT_4K;        /* PA4 = WC */
        default:           return 0;                 /* PA0 = WB */
    }
}

int vmm_map_page(address_space_t *as, virt_addr_t vaddr,
                 phys_addr_t paddr, uint64_t flags, int cache_mode) {
    if (!g_cpu_features.has_nx) {
        flags &= ~PTE_NX;
    }

    uint64_t irq_flags = spin_lock_irqsave(&as->lock);
    uint64_t *pte = vmm_get_pte(as, vaddr, true);
    if (!pte) {
        spin_unlock_irqrestore(&as->lock, irq_flags);
        return -ENOMEM;
    }

    *pte = (paddr & PTE_ADDR_MASK) | flags | PTE_PRESENT | cache_mode_to_pte_bits(cache_mode);
    invlpg(vaddr);
    spin_unlock_irqrestore(&as->lock, irq_flags);
    return 0;
}

int vmm_map_range(address_space_t *as, virt_addr_t vaddr,
                  phys_addr_t paddr, size_t size,
                  uint64_t flags, int cache_mode) {
    size_t aligned = ALIGN_UP(size, PAGE_SIZE);
    for (size_t off = 0; off < aligned; off += PAGE_SIZE) {
        int rc = vmm_map_page(as, vaddr + off, paddr + off, flags, cache_mode);
        if (rc < 0) return rc;
    }
    return 0;
}

void vmm_unmap_page(address_space_t *as, virt_addr_t vaddr, bool free_phys) {
    uint64_t irq_flags = spin_lock_irqsave(&as->lock);
    uint64_t *pte = vmm_get_pte(as, vaddr, false);
    if (pte && (*pte & PTE_PRESENT)) {
        uint64_t old = *pte;
        *pte = 0;
        invlpg(vaddr);
        if (free_phys && !(old & PTE_MMIO)) {
            pmm_unref_page(old & PTE_ADDR_MASK);
        }
    }
    spin_unlock_irqrestore(&as->lock, irq_flags);
}

void vmm_unmap_range(address_space_t *as, virt_addr_t vaddr, size_t size, bool free_phys) {
    size_t aligned = ALIGN_UP(size, PAGE_SIZE);
    for (size_t off = 0; off < aligned; off += PAGE_SIZE) {
        vmm_unmap_page(as, vaddr + off, free_phys);
    }
}

phys_addr_t vmm_virt_to_phys(address_space_t *as, virt_addr_t vaddr) {
    if (vaddr >= g_hhdm_offset && vaddr < g_hhdm_offset + 0x100000000000ULL) {
        return vaddr - g_hhdm_offset;
    }
    uint64_t irq_flags = spin_lock_irqsave(&as->lock);
    uint64_t *pte = vmm_get_pte(as, vaddr, false);
    phys_addr_t pa = 0;
    if (pte && (*pte & PTE_PRESENT)) {
        pa = (*pte & PTE_ADDR_MASK) | (vaddr & (PAGE_SIZE - 1));
    }
    spin_unlock_irqrestore(&as->lock, irq_flags);
    return pa;
}

void *vmm_map_kernel_mmio(phys_addr_t paddr, size_t size, int cache_mode) {
    phys_addr_t aligned_pa = ALIGN_DOWN(paddr, PAGE_SIZE);
    size_t offset = (size_t)(paddr - aligned_pa);
    size_t total_len = ALIGN_UP(size + offset, PAGE_SIZE);

    uint64_t flags = spin_lock_irqsave(&g_kernel_mmio_lock);
    virt_addr_t base_va = g_kernel_mmio_cursor;
    g_kernel_mmio_cursor += total_len + PAGE_SIZE; /* 1 guard page */
    spin_unlock_irqrestore(&g_kernel_mmio_lock, flags);

    if (vmm_map_range(&g_kernel_aspace, base_va, aligned_pa, total_len,
                      PTE_WRITABLE | PTE_MMIO | PTE_NX, cache_mode) < 0) {
        return NULL;
    }
    return (void *)(base_va + offset);
}

/* ==========================================================================
 * Shared Ring-3 Pot Allocators ("всё в одном котле ring 3")
 * ========================================================================== */

virt_addr_t vmm_ring3_pot_alloc_pages(size_t pages, uint64_t pte_flags) {
    if (pages == 0) return 0;
    size_t bytes = pages * PAGE_SIZE;

    uint64_t lock_flags = spin_lock_irqsave(&g_ring3_pot_lock);
    virt_addr_t base = g_ring3_sys_cursor;
    g_ring3_sys_cursor += bytes + PAGE_SIZE;
    spin_unlock_irqrestore(&g_ring3_pot_lock, lock_flags);

    for (size_t i = 0; i < pages; i++) {
        phys_addr_t pa = pmm_alloc_page();
        if (!pa) return 0;
        if (vmm_map_page(&g_kernel_aspace, base + i * PAGE_SIZE, pa,
                         pte_flags | PTE_USER | PTE_PRESENT, VMM_CACHE_WB) < 0) {
            return 0;
        }
    }
    return base;
}

virt_addr_t vmm_ring3_pot_map_mmio(phys_addr_t phys_bar, size_t size, int cache_mode) {
    phys_addr_t aligned_pa = ALIGN_DOWN(phys_bar, PAGE_SIZE);
    size_t offset = (size_t)(phys_bar - aligned_pa);
    size_t total = ALIGN_UP(size + offset, PAGE_SIZE);

    uint64_t lock_flags = spin_lock_irqsave(&g_ring3_pot_lock);
    virt_addr_t base = g_ring3_mmio_cursor;
    g_ring3_mmio_cursor += total + PAGE_SIZE;
    spin_unlock_irqrestore(&g_ring3_pot_lock, lock_flags);

    if (vmm_map_range(&g_kernel_aspace, base, aligned_pa, total,
                      PTE_USER | PTE_WRITABLE | PTE_MMIO | PTE_NX, cache_mode) < 0) {
        return 0;
    }
    return base + offset;
}

virt_addr_t vmm_ring3_pot_alloc_dma(size_t size, bool dma32, phys_addr_t *out_phys) {
    size_t pages = ALIGN_UP(size, PAGE_SIZE) / PAGE_SIZE;
    if (pages == 0) pages = 1;

    phys_addr_t pa = dma32 ? pmm_alloc_dma32_pages(pages) : pmm_alloc_pages(pages);
    if (!pa) return 0;

    uint64_t lock_flags = spin_lock_irqsave(&g_ring3_pot_lock);
    virt_addr_t base = g_ring3_dma_cursor;
    g_ring3_dma_cursor += pages * PAGE_SIZE + PAGE_SIZE;
    spin_unlock_irqrestore(&g_ring3_pot_lock, lock_flags);

    if (vmm_map_range(&g_kernel_aspace, base, pa, pages * PAGE_SIZE,
                      PTE_USER | PTE_WRITABLE | PTE_MMIO | PTE_NX, VMM_CACHE_UC) < 0) {
        pmm_free_pages(pa, pages);
        return 0;
    }

    if (out_phys) *out_phys = pa;
    return base;
}

/* ==========================================================================
 * VMA Management, Copy-on-Write (`fork`), and Demand Page Faults
 * ========================================================================== */

static uint64_t vma_prot_to_pte(uint32_t prot) {
    uint64_t flags = PTE_USER | PTE_PRESENT;
    if (prot & VMA_WRITE) flags |= PTE_WRITABLE;
    if (!(prot & VMA_EXEC) && g_cpu_features.has_nx) flags |= PTE_NX;
    return flags;
}

struct vm_area *vmm_add_vma(address_space_t *as, virt_addr_t start, virt_addr_t end,
                            uint32_t prot, uint32_t flags,
                            struct vfs_node *file, uint64_t offset, size_t filesz) {
    struct vm_area *vma = kzalloc(sizeof(struct vm_area));
    if (!vma) return NULL;

    vma->start = ALIGN_DOWN(start, PAGE_SIZE);
    vma->end   = ALIGN_UP(end, PAGE_SIZE);
    vma->prot  = prot;
    vma->flags = flags;
    vma->backing_file = file;
    vma->file_offset = offset;
    vma->file_filesz = filesz;

    if (file) {
        __atomic_add_fetch(&file->refcount, 1, __ATOMIC_SEQ_CST);
    }

    uint64_t irq = spin_lock_irqsave(&as->lock);
    list_add_tail(&vma->node, &as->vma_list);
    spin_unlock_irqrestore(&as->lock, irq);
    return vma;
}

struct vm_area *vmm_find_vma(address_space_t *as, virt_addr_t addr) {
    struct vm_area *vma;
    list_for_each_entry(vma, &as->vma_list, node) {
        if (addr >= vma->start && addr < vma->end) {
            return vma;
        }
    }
    return NULL;
}

virt_addr_t vmm_find_free_region(address_space_t *as, virt_addr_t hint, size_t len) {
    size_t aligned_len = ALIGN_UP(len, PAGE_SIZE);
    uint64_t irq = spin_lock_irqsave(&as->lock);
    virt_addr_t cand = hint ? ALIGN_UP(hint, PAGE_SIZE) : as->mmap_cursor;
    if (cand < USER_VA_MIN || cand >= USER_STACK_TOP) {
        cand = as->mmap_cursor;
    }

    bool conflict = true;
    while (conflict) {
        conflict = false;
        struct vm_area *vma;
        list_for_each_entry(vma, &as->vma_list, node) {
            if (cand < vma->end && (cand + aligned_len) > vma->start) {
                cand = ALIGN_UP(vma->end, PAGE_SIZE);
                conflict = true;
                break;
            }
        }
    }

    if (!hint && cand + aligned_len > as->mmap_cursor) {
        as->mmap_cursor = cand + aligned_len;
    }
    spin_unlock_irqrestore(&as->lock, irq);
    return cand;
}

int vmm_protect_range(address_space_t *as, virt_addr_t start, size_t len, uint32_t prot) {
    start = ALIGN_DOWN(start, PAGE_SIZE);
    virt_addr_t end = ALIGN_UP(start + len, PAGE_SIZE);
    if (end <= start) return 0;

    uint64_t irq = spin_lock_irqsave(&as->lock);
    struct vm_area *vma, *tmp;
    list_for_each_entry_safe(vma, tmp, &as->vma_list, node) {
        if (vma->end <= start || vma->start >= end) continue;

        if (vma->start < start) {
            struct vm_area *mid = kzalloc(sizeof(*mid));
            if (mid) {
                *mid = *vma;
                size_t delta = (size_t)(start - vma->start);
                mid->start = start;
                if (mid->backing_file) {
                    __atomic_add_fetch(&mid->backing_file->refcount, 1, __ATOMIC_SEQ_CST);
                    mid->file_offset += delta;
                    mid->file_filesz = (mid->file_filesz > delta) ? (mid->file_filesz - delta) : 0;
                }
                if (vma->file_filesz > delta) vma->file_filesz = delta;
                vma->end = start;
                list_add(&mid->node, &vma->node);
                vma = mid;
            }
        }
        if (vma->end > end) {
            struct vm_area *tail = kzalloc(sizeof(*tail));
            if (tail) {
                *tail = *vma;
                size_t delta = (size_t)(end - vma->start);
                tail->start = end;
                if (tail->backing_file) {
                    __atomic_add_fetch(&tail->backing_file->refcount, 1, __ATOMIC_SEQ_CST);
                    tail->file_offset += delta;
                    tail->file_filesz = (tail->file_filesz > delta) ? (tail->file_filesz - delta) : 0;
                }
                if (vma->file_filesz > delta) vma->file_filesz = delta;
                vma->end = end;
                list_add(&tail->node, &vma->node);
            }
        }
        vma->prot = prot;
    }

    for (virt_addr_t va = start; va < end; va += PAGE_SIZE) {
        uint64_t *pte = vmm_get_pte(as, va, false);
        if (pte && (*pte & PTE_PRESENT)) {
            uint64_t page_flags = vma_prot_to_pte(prot);
            phys_addr_t pa = *pte & PTE_ADDR_MASK;
            uint64_t preserve = *pte & (PTE_MMIO | PTE_COW);
            if (preserve & PTE_COW) {
                page_flags &= ~PTE_WRITABLE;
            }
            *pte = pa | page_flags | preserve;
            invlpg(va);
        }
    }
    spin_unlock_irqrestore(&as->lock, irq);
    return 0;
}

address_space_t *vmm_clone_address_space(address_space_t *src) {
    address_space_t *dst = vmm_create_address_space();
    if (!dst) return NULL;

    uint64_t irq = spin_lock_irqsave(&src->lock);
    dst->brk_start = src->brk_start;
    dst->brk_current = src->brk_current;
    dst->mmap_cursor = src->mmap_cursor;

    /* Copy VMA descriptors */
    struct vm_area *svma;
    list_for_each_entry(svma, &src->vma_list, node) {
        struct vm_area *dvma = kzalloc(sizeof(struct vm_area));
        if (!dvma) {
            spin_unlock_irqrestore(&src->lock, irq);
            vmm_destroy_address_space(dst);
            return NULL;
        }
        *dvma = *svma;
        if (dvma->backing_file) {
            __atomic_add_fetch(&dvma->backing_file->refcount, 1, __ATOMIC_SEQ_CST);
        }
        list_add_tail(&dvma->node, &dst->vma_list);
    }

    /* Clone private user PML4 entries [0..254] using Copy-on-Write (`PTE_COW`) */
    for (size_t i4 = 0; i4 < RING3_POT_PML4_IDX; i4++) {
        if (!(src->pml4_virt[i4] & PTE_PRESENT)) continue;
        uint64_t *pdpt = (uint64_t *)phys_to_virt(src->pml4_virt[i4] & PTE_ADDR_MASK);

        for (size_t i3 = 0; i3 < 512; i3++) {
            if (!(pdpt[i3] & PTE_PRESENT) || (pdpt[i3] & PTE_HUGE)) continue;
            uint64_t *pd = (uint64_t *)phys_to_virt(pdpt[i3] & PTE_ADDR_MASK);

            for (size_t i2 = 0; i2 < 512; i2++) {
                if (!(pd[i2] & PTE_PRESENT) || (pd[i2] & PTE_HUGE)) continue;
                uint64_t *pt = (uint64_t *)phys_to_virt(pd[i2] & PTE_ADDR_MASK);

                for (size_t i1 = 0; i1 < 512; i1++) {
                    uint64_t pte = pt[i1];
                    if (!(pte & PTE_PRESENT)) continue;

                    virt_addr_t va = (i4 << 39) | (i3 << 30) | (i2 << 21) | (i1 << 12);
                    phys_addr_t pa = pte & PTE_ADDR_MASK;
                    uint64_t flags = pte & ~PTE_ADDR_MASK;

                    struct vm_area *vma = vmm_find_vma(src, va);
                    bool shared = (vma && (vma->flags & VMA_SHARED)) || (pte & PTE_MMIO);

                    if (!shared && ((pte & PTE_WRITABLE) || (pte & PTE_COW))) {
                        flags = (flags & ~PTE_WRITABLE) | PTE_COW;
                        pt[i1] = pa | flags;
                        invlpg(va);
                    }

                    if (!(pte & PTE_MMIO)) {
                        pmm_ref_page(pa);
                    }

                    uint64_t *dpte = vmm_get_pte(dst, va, true);
                    if (dpte) {
                        *dpte = pa | flags;
                    }
                }
            }
        }
    }

    spin_unlock_irqrestore(&src->lock, irq);
    smp_tlb_shootdown_all();
    return dst;
}

bool vmm_handle_page_fault(address_space_t *as, virt_addr_t fault_addr, uint64_t error_code) {
    if (!as || fault_addr >= USER_STACK_TOP + 0x10000ULL) {
        return false;
    }

    virt_addr_t page_va = ALIGN_DOWN(fault_addr, PAGE_SIZE);
    bool is_present = (error_code & (1ULL << 0)) != 0;
    bool is_write   = (error_code & (1ULL << 1)) != 0;

    uint64_t irq = spin_lock_irqsave(&as->lock);
    struct vm_area *vma = vmm_find_vma(as, page_va);

    /* Case 1: Copy-on-Write write fault on a present page */
    if (is_present && is_write) {
        uint64_t *pte = vmm_get_pte(as, page_va, false);
        if (pte && (*pte & PTE_PRESENT) && (*pte & PTE_COW)) {
            phys_addr_t old_pa = *pte & PTE_ADDR_MASK;
            uint64_t flags = (*pte & ~(PTE_ADDR_MASK | PTE_COW)) | PTE_WRITABLE;

            if (pmm_get_refcount(old_pa) == 1) {
                /* Sole owner left: upgrade in place without copying */
                *pte = old_pa | flags;
                invlpg(page_va);
                spin_unlock_irqrestore(&as->lock, irq);
                return true;
            }

            spin_unlock_irqrestore(&as->lock, irq);
            phys_addr_t new_pa = pmm_alloc_page();
            if (!new_pa) return false;
            memcpy(phys_to_virt(new_pa), phys_to_virt(old_pa), PAGE_SIZE);

            irq = spin_lock_irqsave(&as->lock);
            pte = vmm_get_pte(as, page_va, false);
            if (pte && (*pte & PTE_ADDR_MASK) == old_pa) {
                *pte = new_pa | flags;
                invlpg(page_va);
                pmm_unref_page(old_pa);
            } else {
                pmm_free_page(new_pa);
            }
            spin_unlock_irqrestore(&as->lock, irq);
            return true;
        }
        spin_unlock_irqrestore(&as->lock, irq);
        return false;
    }

    /* Case 2: Demand-paged VMA (anonymous mmap/brk/stack or file-backed ELF/mmap) */
    if (!is_present && vma) {
        if (is_write && !(vma->prot & VMA_WRITE)) {
            spin_unlock_irqrestore(&as->lock, irq);
            return false;
        }

        uint64_t pte_flags = vma_prot_to_pte(vma->prot);
        struct vfs_node *backing = vma->backing_file;
        uint64_t f_off = vma->file_offset + (page_va - vma->start);
        size_t   vma_rel = (size_t)(page_va - vma->start);
        size_t   filesz = vma->file_filesz;
        spin_unlock_irqrestore(&as->lock, irq);

        phys_addr_t new_pa = pmm_alloc_page();
        if (!new_pa) return false;

        if (backing && backing->ops && backing->ops->read && vma_rel < filesz) {
            size_t to_read = MIN((size_t)PAGE_SIZE, filesz - vma_rel);
            backing->ops->read(backing, phys_to_virt(new_pa), to_read, f_off, 0);
        }

        irq = spin_lock_irqsave(&as->lock);
        uint64_t *pte = vmm_get_pte(as, page_va, true);
        if (pte && !(*pte & PTE_PRESENT)) {
            *pte = new_pa | pte_flags;
            invlpg(page_va);
        } else {
            pmm_free_page(new_pa);
        }
        spin_unlock_irqrestore(&as->lock, irq);
        return true;
    }

    spin_unlock_irqrestore(&as->lock, irq);
    return false;
}

/* ==========================================================================
 * Safe User Pointer Validation & Copy Routines
 * ========================================================================== */

static bool check_user_range_mapped(const void *uptr, size_t len, bool write) {
    if (len == 0) return true;
    virt_addr_t start = (virt_addr_t)uptr;
    virt_addr_t end = start + len;
    if (end < start || end > RING3_POT_END) {
        return false;
    }

    thread_t *cur = sched_current_thread();
    address_space_t *as = (cur && cur->proc && cur->proc->aspace)
                        ? cur->proc->aspace
                        : &g_kernel_aspace;

    for (virt_addr_t va = ALIGN_DOWN(start, PAGE_SIZE); va < end; va += PAGE_SIZE) {
        uint64_t *pte = vmm_get_pte(as, va, false);
        if (!pte || !(*pte & PTE_PRESENT) || (write && !(*pte & PTE_WRITABLE))) {
            if (!vmm_handle_page_fault(as, va, write ? 0x6 : 0x4)) {
                return false;
            }
        }
    }
    return true;
}

int copy_from_user(void *dst, const void *user_src, size_t len) {
    if (len == 0) return 0;
    if (!user_src || !check_user_range_mapped(user_src, len, false)) {
        return -EFAULT;
    }
    memcpy(dst, user_src, len);
    return 0;
}

int copy_to_user(void *user_dst, const void *src, size_t len) {
    if (len == 0) return 0;
    if (!user_dst || !check_user_range_mapped(user_dst, len, true)) {
        return -EFAULT;
    }
    memcpy(user_dst, src, len);
    return 0;
}

ssize_t strncpy_from_user(char *dst, const char *user_src, size_t max_len) {
    if (!user_src || max_len == 0) return -EFAULT;
    for (size_t i = 0; i < max_len; i++) {
        char c;
        if (!check_user_range_mapped(user_src + i, 1, false)) {
            return -EFAULT;
        }
        c = user_src[i];
        dst[i] = c;
        if (c == '\0') {
            return (ssize_t)i;
        }
    }
    dst[max_len - 1] = '\0';
    return -ENAMETOOLONG;
}
