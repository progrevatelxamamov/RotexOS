/*
 * RotexOS - 4-Level x86_64 Virtual Memory Manager (VMM) & Shared Ring-3 Pot
 *
 * Implements:
 *   - Higher-Half Direct Map (HHDM) + Kernel mappings in upper PML4[256..511]
 *   - Per-process user address space in lower PML4[0..254]
 *   - Shared "Ring 3 Pot" PML4[255] (0x00007F8000000000 - 0x00007FFFFFFFFFFF):
 *     A globally shared Ring-3 region where `.sys` drivers, shared device MMIO
 *     apertures, DMA rings, and IPC channels reside across all Ring-3 servers!
 *   - Copy-on-Write (CoW) page fault handling for Linux `fork()` / `clone()`
 *   - Demand-zero anonymous VMA fault handling (`mmap`, `brk`, stack growth)
 *   - Write-Combining (WC) & Uncacheable (UC) PAT flags for GOP/DRM/Wayland
 *     framebuffers and PCIe BARs.
 */

#ifndef ROTEX_MM_VMM_H
#define ROTEX_MM_VMM_H

#include <rotex/types.h>
#include <rotex/sync.h>
#include <rotex/list.h>

/* x86_64 Page Table Entry flags */
#define PTE_PRESENT         (1ULL << 0)
#define PTE_WRITABLE        (1ULL << 1)
#define PTE_USER            (1ULL << 2)
#define PTE_PWT             (1ULL << 3)
#define PTE_PCD             (1ULL << 4)
#define PTE_ACCESSED        (1ULL << 5)
#define PTE_DIRTY           (1ULL << 6)
#define PTE_HUGE            (1ULL << 7)
#define PTE_PAT_4K          (1ULL << 7)
#define PTE_GLOBAL          (1ULL << 8)
#define PTE_COW             (1ULL << 9)   /* OS-available bit: Copy-on-Write */
#define PTE_MMIO            (1ULL << 10)  /* OS-available bit: Unmanaged MMIO/DMA */
#define PTE_NX              (1ULL << 63)

#define PTE_ADDR_MASK       0x000FFFFFFFFFF000ULL

/* PAT cache modes */
#define VMM_CACHE_WB        0
#define VMM_CACHE_UC        1
#define VMM_CACHE_WC        2

/* Canonical User & Shared Ring-3 Pot Layout */
#define USER_VA_MIN             0x0000000000400000ULL
#define USER_MMAP_BASE          0x0000700000000000ULL
#define USER_INTERP_BASE        0x00007E0000000000ULL
#define USER_STACK_TOP          0x00007F0000000000ULL
#define USER_STACK_DEFAULT_SIZE (8ULL * 1024ULL * 1024ULL)
#define USER_VDSO_BASE          0x00007F0000001000ULL

/* PML4 entry 255: The Shared Ring-3 Pot ("всё в одном котле ring 3") */
#define RING3_POT_PML4_IDX      255
#define RING3_POT_BASE          0x00007F8000000000ULL
#define RING3_POT_SYS_BASE      0x00007F8000000000ULL /* .sys Ring-3 driver code/data */
#define RING3_POT_MMIO_BASE     0x00007FA000000000ULL /* PCI BAR MMIO mapped for Ring 3 */
#define RING3_POT_DMA_BASE      0x00007FC000000000ULL /* Shared DMA rings & buffers */
#define RING3_POT_SHM_BASE      0x00007FE000000000ULL /* Wayland / memfd / shm buffers */
#define RING3_POT_END           0x0000800000000000ULL

/* Virtual Memory Area (VMA) descriptor for Linux mmap/mprotect/munmap/fork */
#define VMA_READ            (1U << 0)
#define VMA_WRITE           (1U << 1)
#define VMA_EXEC            (1U << 2)
#define VMA_SHARED          (1U << 3)
#define VMA_ANONYMOUS       (1U << 4)
#define VMA_GROWSDOWN       (1U << 5)
#define VMA_DEVICE_MMIO     (1U << 6)

struct vfs_node;

struct vm_area {
    struct list_head  node;
    virt_addr_t       start;
    virt_addr_t       end;
    uint32_t          prot;         /* VMA_READ | VMA_WRITE | VMA_EXEC */
    uint32_t          flags;        /* VMA_SHARED | VMA_ANONYMOUS | ... */
    struct vfs_node  *backing_file;
    uint64_t          file_offset;
    size_t            file_filesz;  /* Initialized bytes from file (rest zeroed for BSS) */
};

typedef struct address_space {
    phys_addr_t       pml4_phys;
    uint64_t         *pml4_virt;
    spinlock_t        lock;
    struct list_head  vma_list;
    virt_addr_t       brk_start;
    virt_addr_t       brk_current;
    virt_addr_t       mmap_cursor;
    volatile uint32_t refcount;
} address_space_t;

extern address_space_t g_kernel_aspace;

void             vmm_init(void);
address_space_t *vmm_create_address_space(void);
address_space_t *vmm_clone_address_space(address_space_t *src);
void             vmm_retain_address_space(address_space_t *as);
void             vmm_destroy_address_space(address_space_t *as);
void             vmm_switch_address_space(address_space_t *as);

int              vmm_map_page(address_space_t *as, virt_addr_t vaddr,
                              phys_addr_t paddr, uint64_t flags, int cache_mode);
int              vmm_map_range(address_space_t *as, virt_addr_t vaddr,
                               phys_addr_t paddr, size_t size,
                               uint64_t flags, int cache_mode);
void             vmm_unmap_page(address_space_t *as, virt_addr_t vaddr, bool free_phys);
void             vmm_unmap_range(address_space_t *as, virt_addr_t vaddr,
                                 size_t size, bool free_phys);
phys_addr_t      vmm_virt_to_phys(address_space_t *as, virt_addr_t vaddr);
uint64_t        *vmm_get_pte(address_space_t *as, virt_addr_t vaddr, bool allocate);

/* Kernel MMIO mapping helper (used by uACPI, APIC, HPET, PCI ECAM) */
void            *vmm_map_kernel_mmio(phys_addr_t paddr, size_t size, int cache_mode);

/* Shared Ring-3 Pot allocator (maps code, MMIO, or DMA into PML4[255] for all tasks) */
virt_addr_t      vmm_ring3_pot_alloc_pages(size_t pages, uint64_t pte_flags);
virt_addr_t      vmm_ring3_pot_map_mmio(phys_addr_t phys_bar, size_t size, int cache_mode);
virt_addr_t      vmm_ring3_pot_alloc_dma(size_t size, bool dma32, phys_addr_t *out_phys);

/* VMA management & page fault handler */
struct vm_area  *vmm_add_vma(address_space_t *as, virt_addr_t start, virt_addr_t end,
                             uint32_t prot, uint32_t flags,
                             struct vfs_node *file, uint64_t offset, size_t filesz);
struct vm_area  *vmm_find_vma(address_space_t *as, virt_addr_t addr);
virt_addr_t      vmm_find_free_region(address_space_t *as, virt_addr_t hint, size_t len);
int              vmm_protect_range(address_space_t *as, virt_addr_t start, size_t len, uint32_t prot);
bool             vmm_handle_page_fault(address_space_t *as, virt_addr_t fault_addr,
                                       uint64_t error_code);

/* Safe user memory copy helpers */
int              copy_from_user(void *dst, const void *user_src, size_t len);
int              copy_to_user(void *user_dst, const void *src, size_t len);
ssize_t          strncpy_from_user(char *dst, const char *user_src, size_t max_len);

#endif /* ROTEX_MM_VMM_H */
