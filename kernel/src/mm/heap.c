/*
 * RotexOS - SMP Kernel Heap Allocator (Power-of-Two Slab + Multi-Page Big Blocks)
 *
 * Size classes: 16, 32, 64, 128, 256, 512, 1024, 2048 bytes.
 * Larger allocations (> 2048 bytes) allocate whole contiguous HHDM pages from PMM.
 */

#include <mm/heap.h>
#include <mm/pmm.h>
#include <rotex/string.h>
#include <rotex/sync.h>
#include <rotex/klog.h>

#define HEAP_MAGIC_SLAB     0x524F5458534C4142ULL /* "ROTXSLAB" */
#define HEAP_MAGIC_BIG      0x524F545842494742ULL /* "ROTXBIGB" */
#define NUM_SLAB_CLASSES    8

struct slab_free_obj {
    struct slab_free_obj *next;
};

struct slab_page_hdr {
    uint64_t              magic;
    struct slab_page_hdr *next_page;
    struct slab_free_obj *freelist;
    uint32_t              class_idx;
    uint32_t              obj_size;
    uint32_t              in_use;
    uint32_t              capacity;
};

struct big_alloc_hdr {
    uint64_t magic;
    size_t   total_pages;
    size_t   payload_size;
    uint64_t reserved;
};

static const uint32_t g_slab_sizes[NUM_SLAB_CLASSES] = {
    16, 32, 64, 128, 256, 512, 1024, 2048
};

static struct slab_page_hdr *g_slab_heads[NUM_SLAB_CLASSES];
static spinlock_t g_heap_lock = SPINLOCK_INIT;

void kheap_init(void) {
    for (int i = 0; i < NUM_SLAB_CLASSES; i++) {
        g_slab_heads[i] = NULL;
    }
    klog(KLOG_INFO, "kheap", "SMP slab allocator initialized (16B..2048B + page allocator)");
}

static int size_to_class(size_t size) {
    for (int i = 0; i < NUM_SLAB_CLASSES; i++) {
        if (size <= g_slab_sizes[i]) {
            return i;
        }
    }
    return -1;
}

static struct slab_page_hdr *alloc_new_slab_page(int class_idx) {
    phys_addr_t paddr = pmm_alloc_page();
    if (!paddr) return NULL;

    struct slab_page_hdr *hdr = (struct slab_page_hdr *)phys_to_virt(paddr);
    uint32_t obj_size = g_slab_sizes[class_idx];
    size_t hdr_aligned = ALIGN_UP(sizeof(struct slab_page_hdr), 16);
    size_t usable = PAGE_SIZE - hdr_aligned;
    uint32_t cap = (uint32_t)(usable / obj_size);

    hdr->magic = HEAP_MAGIC_SLAB;
    hdr->next_page = NULL;
    hdr->freelist = NULL;
    hdr->class_idx = (uint32_t)class_idx;
    hdr->obj_size = obj_size;
    hdr->in_use = 0;
    hdr->capacity = cap;

    uint8_t *base = (uint8_t *)hdr + hdr_aligned;
    for (uint32_t i = 0; i < cap; i++) {
        struct slab_free_obj *obj = (struct slab_free_obj *)(base + (cap - 1 - i) * obj_size);
        obj->next = hdr->freelist;
        hdr->freelist = obj;
    }
    return hdr;
}

void *kmalloc(size_t size) {
    if (size == 0) size = 16;

    int cls = size_to_class(size);
    if (cls >= 0) {
        uint64_t flags = spin_lock_irqsave(&g_heap_lock);
        struct slab_page_hdr *page = g_slab_heads[cls];
        while (page && !page->freelist) {
            page = page->next_page;
        }
        if (!page) {
            spin_unlock_irqrestore(&g_heap_lock, flags);
            struct slab_page_hdr *new_page = alloc_new_slab_page(cls);
            if (!new_page) return NULL;
            flags = spin_lock_irqsave(&g_heap_lock);
            new_page->next_page = g_slab_heads[cls];
            g_slab_heads[cls] = new_page;
            page = new_page;
        }
        struct slab_free_obj *obj = page->freelist;
        page->freelist = obj->next;
        page->in_use++;
        spin_unlock_irqrestore(&g_heap_lock, flags);
        return (void *)obj;
    }

    /* Large allocation (> 2048B) */
    size_t total_bytes = ALIGN_UP(sizeof(struct big_alloc_hdr) + size, PAGE_SIZE);
    size_t pages = total_bytes / PAGE_SIZE;
    phys_addr_t paddr = pmm_alloc_pages(pages);
    if (!paddr) return NULL;

    struct big_alloc_hdr *bhdr = (struct big_alloc_hdr *)phys_to_virt(paddr);
    bhdr->magic = HEAP_MAGIC_BIG;
    bhdr->total_pages = pages;
    bhdr->payload_size = size;
    bhdr->reserved = 0;
    return (void *)(bhdr + 1);
}

void *kzalloc(size_t size) {
    void *ptr = kmalloc(size);
    if (ptr) {
        memset(ptr, 0, size);
    }
    return ptr;
}

void *kcalloc(size_t nmemb, size_t size) {
    if (nmemb != 0 && size > SIZE_MAX / nmemb) {
        return NULL;
    }
    return kzalloc(nmemb * size);
}

void kfree(void *ptr) {
    if (!ptr) return;

    uintptr_t page_base = ALIGN_DOWN((uintptr_t)ptr, PAGE_SIZE);
    uint64_t magic = *(const uint64_t *)page_base;

    if (magic == HEAP_MAGIC_SLAB) {
        uint64_t flags = spin_lock_irqsave(&g_heap_lock);
        struct slab_page_hdr *hdr = (struct slab_page_hdr *)page_base;
        struct slab_free_obj *obj = (struct slab_free_obj *)ptr;
        obj->next = hdr->freelist;
        hdr->freelist = obj;
        if (hdr->in_use > 0) hdr->in_use--;
        spin_unlock_irqrestore(&g_heap_lock, flags);
        return;
    }

    if (magic == HEAP_MAGIC_BIG) {
        struct big_alloc_hdr *bhdr = (struct big_alloc_hdr *)page_base;
        size_t pages = bhdr->total_pages;
        bhdr->magic = 0;
        pmm_free_pages(virt_to_phys_hhdm((const void *)page_base), pages);
        return;
    }

    klog(KLOG_WARN, "kheap", "kfree: unrecognized pointer %p (magic=%#llx)",
         ptr, (unsigned long long)magic);
}

void *krealloc(void *ptr, size_t new_size) {
    if (!ptr) return kmalloc(new_size);
    if (new_size == 0) {
        kfree(ptr);
        return NULL;
    }

    uintptr_t page_base = ALIGN_DOWN((uintptr_t)ptr, PAGE_SIZE);
    uint64_t magic = *(const uint64_t *)page_base;
    size_t old_size = 0;

    if (magic == HEAP_MAGIC_SLAB) {
        struct slab_page_hdr *hdr = (struct slab_page_hdr *)page_base;
        old_size = hdr->obj_size;
        if (new_size <= old_size) return ptr;
    } else if (magic == HEAP_MAGIC_BIG) {
        struct big_alloc_hdr *bhdr = (struct big_alloc_hdr *)page_base;
        old_size = bhdr->payload_size;
        if (new_size <= old_size) {
            bhdr->payload_size = new_size;
            return ptr;
        }
    } else {
        return NULL;
    }

    void *new_ptr = kmalloc(new_size);
    if (!new_ptr) return NULL;
    memcpy(new_ptr, ptr, MIN(old_size, new_size));
    kfree(ptr);
    return new_ptr;
}
