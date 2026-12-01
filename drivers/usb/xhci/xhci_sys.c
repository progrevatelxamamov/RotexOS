/*
 * RotexOS - `xhci.sys` Ring-3 USB Core & Host Controller Driver
 *           Powered by coreboot's battle-tested `libpayload` USB Stack!
 *
 * Integrates:
 *   - `libpayload` xHCI (USB 3.x), EHCI (USB 2.0), OHCI & UHCI (USB 1.1)
 *   - `libpayload` Generic Hub + External USB 2.0/3.0 Hub Driver (`usbhub`)
 *   - `libpayload` USB HID Boot Keyboard Driver (`usbhid`) + Boot Mouse
 *   - `libpayload` USB Mass Storage Bulk-Only Transport (`usbmsc`) -> `/dev/usb0`
 *
 * Includes full 64-bit PCIe BAR0|BAR1 MMIO support and BIOS-to-OS Ownership
 * Handoff (`USBLEGSUP` / `EECP`) for real Intel, AMD, ASMedia, and Renesas PCs!
 */

#include <libpayload-config.h>
#include <commonlib/bsd/compiler.h>
#include <usb/usb.h>
#include <usb/usbmsc.h>
#include <usb/usbdisk.h>
#include <keycodes.h>
#include "xhci.h"
#include "ehci.h"
#include "ohci.h"
#include "uhci.h"

/* ==========================================================================
 * Raw RotexOS Ring-3 `.sys` Syscall Interface (zero header collisions)
 * ========================================================================== */

#define SYS_ROTEX_DRV_LOG           0x1000
#define SYS_ROTEX_PCI_QUERY         0x1001
#define SYS_ROTEX_PCI_CFG_RW        0x1002
#define SYS_ROTEX_MAP_MMIO          0x1003
#define SYS_ROTEX_ALLOC_DMA         0x1004
#define SYS_ROTEX_SUBSYS_REGISTER   0x1007
#define SYS_ROTEX_SUBSYS_OP         0x1008

#define __NR_sched_yield            24
#define __NR_nanosleep              35
#define __NR_exit                   60
#define __NR_gettimeofday           96

#define SUBSYS_STORAGE              1
#define SUBSYS_USB                  3
#define SUBSYS_INPUT                6
#define SUBSYS_USB_IPC              8

#define USB_IPC_SLOTS               8
#define USB_IPC_OP_CONTROL          1
#define USB_IPC_OP_BULK_IN          2
#define USB_IPC_OP_BULK_OUT         3

struct usb_cauldron_dev_entry {
    uint8_t  present;
    uint8_t  claimed;
    uint8_t  speed;
    uint8_t  dev_class;
    uint8_t  dev_subclass;
    uint8_t  dev_protocol;
    uint16_t vendor_id;
    uint16_t product_id;
    uint16_t bcd_device;
    uint8_t  num_endpoints;
    uint8_t  ep_addr[12];
    uint8_t  ep_type[12];
    uint16_t ep_mps[12];
};

struct usb_cauldron_urb {
    volatile uint32_t status;
    uint32_t          slot_idx;
    uint32_t          op;
    uint8_t           ep_addr;
    uint8_t           bmRequestType;
    uint8_t           bRequest;
    uint8_t           reserved;
    uint16_t          wValue;
    uint16_t          wIndex;
    uint32_t          length;
    int32_t           actual_or_rc;
    uint32_t          timeout_us;
    uint64_t          data_va;
};

struct usb_cauldron_broker {
    uint32_t                      magic;
    volatile uint32_t             dev_count;
    struct usb_cauldron_dev_entry devs[USB_IPC_SLOTS];
    struct usb_cauldron_urb       urb;
};

#define DRV_CACHE_UC                1

struct rotex_pci_dev_info {
    uint16_t segment;
    uint8_t  bus;
    uint8_t  slot;
    uint8_t  func;
    uint8_t  irq_line;
    uint8_t  irq_pin;
    uint8_t  prog_if;
    uint8_t  subclass;
    uint8_t  class_code;
    uint8_t  revision;
    uint16_t vendor_id;
    uint16_t device_id;
    uint16_t subsys_vendor;
    uint16_t subsys_id;
    uint64_t bar_phys[6];
    uint64_t bar_size[6];
    uint32_t bar_flags[6];
};

struct blk_io_ring_entry {
    volatile uint32_t status;
    uint32_t          op;
    uint64_t          lba;
    uint32_t          sector_count;
    uint32_t          reserved;
    uint64_t          dma_vaddr;
    uint64_t          dma_paddr;
};

struct usb_device_desc_summary {
    uint8_t  bus_id;
    uint8_t  port_id;
    uint8_t  speed;
    uint8_t  dev_class;
    uint8_t  dev_subclass;
    uint8_t  dev_protocol;
    uint16_t vendor_id;
    uint16_t product_id;
};

static inline int64_t r3_syscall5(uint64_t nr, uint64_t a1, uint64_t a2,
                                  uint64_t a3, uint64_t a4, uint64_t a5) {
    int64_t ret;
    register uint64_t r10 __asm__("r10") = a4;
    register uint64_t r8  __asm__("r8")  = a5;
    __asm__ volatile(
        "syscall"
        : "=a"(ret)
        : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8)
        : "rcx", "r11", "memory"
    );
    return ret;
}

static inline void r3_log(const char *msg) {
    r3_syscall5(SYS_ROTEX_DRV_LOG, (uint64_t)"xhci.sys", (uint64_t)msg, 0, 0, 0);
}

static inline void r3_sleep_ns(uint64_t ns) {
    struct { int64_t tv_sec; int64_t tv_nsec; } ts = {
        (int64_t)(ns / 1000000000ULL),
        (int64_t)(ns % 1000000000ULL)
    };
    r3_syscall5(__NR_nanosleep, (uint64_t)&ts, 0, 0, 0, 0);
}

/* ==========================================================================
 * C Runtime Primitives for `libpayload`
 * ========================================================================== */

void *memset(void *s, int c, size_t n) {
    uint8_t *p = (uint8_t *)s;
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)c;
    return s;
}

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s || d >= s + n) {
        for (size_t i = 0; i < n; i++) d[i] = s[i];
    } else {
        for (size_t i = n; i > 0; i--) d[i - 1] = s[i - 1];
    }
    return dst;
}

int memcmp(const void *s1, const void *s2, size_t n) {
    const uint8_t *a = (const uint8_t *)s1;
    const uint8_t *b = (const uint8_t *)s2;
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) return (int)a[i] - (int)b[i];
    }
    return 0;
}

size_t strlen(const char *s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

int strncmp(const char *s1, const char *s2, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c1 = (unsigned char)s1[i];
        unsigned char c2 = (unsigned char)s2[i];
        if (c1 != c2) return (int)c1 - (int)c2;
        if (c1 == '\0') return 0;
    }
    return 0;
}

/* ==========================================================================
 * 32-bit Physical Contiguous DMA Pool + 64-bit MMIO VA<->PA Translation Table
 *
 * All allocations (`malloc`, `calloc`, `memalign`, `dma_malloc`, `dma_memalign`)
 * come from physically contiguous 32-bit (< 4 GiB) uncached DMA chunks so that
 * xHCI 32-bit `ptr_low` TRBs, EHCI 32-bit QHs/qTDs, OHCI EDs/TDs, and UHCI
 * Frame Lists all work with zero bounce-buffer overhead and 100% `virt_to_phys`
 * / `phys_to_virt` reversibility!
 * ========================================================================== */

#define MAX_ADDR_REGIONS    64
#define DMA_CHUNK_BYTES     (2ULL * 1024ULL * 1024ULL) /* 2 MiB contiguous DMA32 per chunk */

struct addr_region {
    uintptr_t va_base;
    uint64_t  pa_base;
    size_t    size;
    size_t    used;
    bool      is_heap;
};

static struct addr_region g_regions[MAX_ADDR_REGIONS];
static size_t g_region_count = 0;

static struct addr_region *alloc_new_dma_chunk(size_t min_bytes) {
    if (g_region_count >= MAX_ADDR_REGIONS) return NULL;
    size_t sz = (min_bytes > DMA_CHUNK_BYTES)
              ? ((min_bytes + 65535ULL) & ~65535ULL)
              : DMA_CHUNK_BYTES;
    uint64_t pa = 0;
    int64_t va = r3_syscall5(SYS_ROTEX_ALLOC_DMA, sz, 1 /* dma32 < 4GiB */, (uint64_t)&pa, 0, 0);
    if (va <= 0 || pa == 0) return NULL;

    memset((void *)va, 0, sz);
    struct addr_region *r = &g_regions[g_region_count++];
    r->va_base = (uintptr_t)va;
    r->pa_base = pa;
    r->size    = sz;
    r->used    = 0;
    r->is_heap = true;
    return r;
}

static void *register_mmio_region(uint64_t phys_bar, size_t bar_size) {
    if (!phys_bar) return NULL;
    if (bar_size < 0x10000) bar_size = 0x10000;

    for (size_t i = 0; i < g_region_count; i++) {
        if (!g_regions[i].is_heap &&
            phys_bar >= g_regions[i].pa_base &&
            phys_bar + bar_size <= g_regions[i].pa_base + g_regions[i].size) {
            return (void *)(g_regions[i].va_base + (phys_bar - g_regions[i].pa_base));
        }
    }
    if (g_region_count >= MAX_ADDR_REGIONS) return NULL;

    int64_t va = r3_syscall5(SYS_ROTEX_MAP_MMIO, phys_bar, bar_size, DRV_CACHE_UC, 0, 0);
    if (va <= 0) return NULL;

    struct addr_region *r = &g_regions[g_region_count++];
    r->va_base = (uintptr_t)va;
    r->pa_base = phys_bar;
    r->size    = bar_size;
    r->used    = bar_size;
    r->is_heap = false;
    return (void *)va;
}

unsigned long lp_rotex_virt_to_phys(const volatile void *virt) {
    uintptr_t v = (uintptr_t)virt;
    if (!v) return 0;
    for (size_t i = 0; i < g_region_count; i++) {
        if (v >= g_regions[i].va_base && v < g_regions[i].va_base + g_regions[i].size) {
            return (unsigned long)(g_regions[i].pa_base + (v - g_regions[i].va_base));
        }
    }
    return 0;
}

void *lp_rotex_phys_to_virt(unsigned long phys) {
    uint64_t p = (uint64_t)phys;
    if (!p) return NULL;
    for (size_t i = 0; i < g_region_count; i++) {
        if (p >= g_regions[i].pa_base && p < g_regions[i].pa_base + g_regions[i].size) {
            return (void *)(g_regions[i].va_base + (p - g_regions[i].pa_base));
        }
    }
    /* Lazy-map 32-bit BAR if EHCI/OHCI passed physical_bar directly */
    return register_mmio_region(p, 0x10000);
}

void *memalign(size_t align, size_t size) {
    if (size == 0) size = 16;
    if (align < 16) align = 16;
    /* Ensure power-of-two alignment */
    if (align & (align - 1)) {
        size_t p2 = 16;
        while (p2 < align) p2 <<= 1;
        align = p2;
    }

    for (size_t i = 0; i < g_region_count; i++) {
        struct addr_region *r = &g_regions[i];
        if (!r->is_heap) continue;
        uint64_t cur_pa = r->pa_base + r->used;
        uint64_t aligned_pa = (cur_pa + align - 1ULL) & ~(uint64_t)(align - 1ULL);
        size_t pad = (size_t)(aligned_pa - cur_pa);
        if (r->used + pad + size <= r->size) {
            void *ptr = (void *)(r->va_base + r->used + pad);
            r->used += pad + size;
            memset(ptr, 0, size);
            return ptr;
        }
    }

    struct addr_region *nr = alloc_new_dma_chunk(size + align);
    if (!nr) return NULL;
    uint64_t aligned_pa = (nr->pa_base + align - 1ULL) & ~(uint64_t)(align - 1ULL);
    size_t pad = (size_t)(aligned_pa - nr->pa_base);
    void *ptr = (void *)(nr->va_base + pad);
    nr->used = pad + size;
    return ptr;
}

void *malloc(size_t size) {
    return memalign(64, size);
}

void *calloc(size_t nmemb, size_t size) {
    return memalign(64, nmemb * size);
}

void free(void *ptr) {
    (void)ptr;
}

int dma_initialized(void) {
    return 1;
}

int dma_coherent(const void *ptr) {
    uintptr_t v = (uintptr_t)ptr;
    for (size_t i = 0; i < g_region_count; i++) {
        if (g_regions[i].is_heap &&
            v >= g_regions[i].va_base &&
            v < g_regions[i].va_base + g_regions[i].size) {
            return 1;
        }
    }
    return 0;
}

void *dma_memalign(size_t align, size_t size) {
    return memalign(align, size);
}

void *dma_malloc(size_t size) {
    return memalign(64, size);
}

/* ==========================================================================
 * Timing, Logging, and Console Input Glue for `libpayload`
 * ========================================================================== */

void (*reset_handler)(void) = NULL;

void ndelay(uint64_t n) {
    if (n >= 1000000ULL) {
        r3_sleep_ns(n);
        return;
    }
    /* Calibrated ~2.5 GHz pause loop for sub-millisecond USB microdelays */
    uint64_t iters = (n / 25ULL) + 1ULL;
    for (uint64_t i = 0; i < iters; i++) {
        __asm__ volatile("pause" ::: "memory");
    }
}

int gettimeofday(struct timeval *tv, void *tz) {
    (void)tz;
    if (!tv) return 0;
    struct { int64_t s; int64_t us; } ktv = { 0, 0 };
    r3_syscall5(__NR_gettimeofday, (uint64_t)&ktv, 0, 0, 0, 0);
    tv->tv_sec  = (time_t)ktv.s;
    tv->tv_usec = (suseconds_t)ktv.us;
    return 0;
}

int printf(const char *fmt, ...) {
    (void)fmt;
    return 0;
}

void abort(void) {
    r3_log("libpayload USB abort() invoked — halting USB thread safely");
    r3_syscall5(__NR_exit, 1, 0, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}

void __attribute__((noreturn)) fatal(const char *msg) {
    r3_log(msg ? msg : "libpayload USB fatal error");
    abort();
}

static struct console_input_driver *g_usb_kbd_in = NULL;

void console_add_input_driver(struct console_input_driver *in) {
    g_usb_kbd_in = in;
    r3_log("libpayload USB HID Boot Keyboard active -> wired to /dev/console");
}

/* ==========================================================================
 * PCI Config Space Glue (`pcidev_t` -> `SYS_ROTEX_PCI_CFG_RW`)
 * ========================================================================== */

static struct rotex_pci_dev_info g_pci_cache[128];
static int64_t g_pci_total = 0;

static int find_pci_idx(pcidev_t dev) {
    uint8_t bus  = (uint8_t)PCI_BUS(dev);
    uint8_t slot = (uint8_t)PCI_SLOT(dev);
    uint8_t func = (uint8_t)PCI_FUNC(dev);
    for (int64_t i = 0; i < g_pci_total; i++) {
        if (g_pci_cache[i].bus == bus &&
            g_pci_cache[i].slot == slot &&
            g_pci_cache[i].func == func) {
            return (int)i;
        }
    }
    return -1;
}

u8 pci_read_config8(pcidev_t dev, u16 reg) {
    int idx = find_pci_idx(dev);
    if (idx < 0) return 0xFF;
    return (u8)r3_syscall5(SYS_ROTEX_PCI_CFG_RW, (uint64_t)idx, reg, 1, 0, 0);
}

u16 pci_read_config16(pcidev_t dev, u16 reg) {
    int idx = find_pci_idx(dev);
    if (idx < 0) return 0xFFFF;
    return (u16)r3_syscall5(SYS_ROTEX_PCI_CFG_RW, (uint64_t)idx, reg, 2, 0, 0);
}

u32 pci_read_config32(pcidev_t dev, u16 reg) {
    int idx = find_pci_idx(dev);
    if (idx < 0) return 0xFFFFFFFFU;
    return (u32)r3_syscall5(SYS_ROTEX_PCI_CFG_RW, (uint64_t)idx, reg, 4, 0, 0);
}

void pci_write_config8(pcidev_t dev, u16 reg, u8 val) {
    int idx = find_pci_idx(dev);
    if (idx >= 0) r3_syscall5(SYS_ROTEX_PCI_CFG_RW, (uint64_t)idx, reg, 1, 1, val);
}

void pci_write_config16(pcidev_t dev, u16 reg, u16 val) {
    int idx = find_pci_idx(dev);
    if (idx >= 0) r3_syscall5(SYS_ROTEX_PCI_CFG_RW, (uint64_t)idx, reg, 2, 1, val);
}

void pci_write_config32(pcidev_t dev, u16 reg, u32 val) {
    int idx = find_pci_idx(dev);
    if (idx >= 0) r3_syscall5(SYS_ROTEX_PCI_CFG_RW, (uint64_t)idx, reg, 4, 1, val);
}

/* ==========================================================================
 * BIOS-to-OS Handoff for Real Hardware xHCI (`USBLEGSUP`) & EHCI (`EECP`)
 * ========================================================================== */

static void xhci_bios_handoff(volatile uint8_t *mmio, size_t bar_sz) {
    uint32_t hccparams1 = *(volatile uint32_t *)(mmio + 0x10);
    uint32_t xecp_off = ((hccparams1 >> 16) & 0xFFFFU) << 2;
    int guard = 48;
    while (xecp_off != 0 && xecp_off + 8 <= bar_sz && guard-- > 0) {
        volatile uint32_t *ecap = (volatile uint32_t *)(mmio + xecp_off);
        uint32_t val = *ecap;
        if ((val & 0xFFU) == 1U) { /* USB Legacy Support Capability */
            *ecap = val | (1U << 24); /* Set HC OS Owned Semaphore */
            for (int w = 0; w < 200 && (*ecap & (1U << 16)); w++) {
                r3_sleep_ns(1000000ULL);
            }
            /* Disable SMI on USB Legacy Support Control/Status (`ecap + 1`) */
            ecap[1] &= ~0x0000E00FU;
            break;
        }
        uint32_t next = ((val >> 8) & 0xFFU) << 2;
        if (!next) break;
        xecp_off += next;
    }
}

static void ehci_bios_handoff(uint32_t pci_idx, volatile uint8_t *mmio) {
    uint32_t hccparams = *(volatile uint32_t *)(mmio + 0x08);
    uint8_t eecp = (uint8_t)((hccparams >> 8) & 0xFFU);
    int guard = 16;
    while (eecp >= 0x40 && guard-- > 0) {
        uint32_t legsup = (uint32_t)r3_syscall5(SYS_ROTEX_PCI_CFG_RW, pci_idx, eecp, 4, 0, 0);
        if ((legsup & 0xFFU) == 0x01U) {
            r3_syscall5(SYS_ROTEX_PCI_CFG_RW, pci_idx, eecp, 4, 1, legsup | (1U << 24));
            for (int w = 0; w < 200; w++) {
                uint32_t cur = (uint32_t)r3_syscall5(SYS_ROTEX_PCI_CFG_RW, pci_idx, eecp, 4, 0, 0);
                if (!(cur & (1U << 16))) break;
                r3_sleep_ns(1000000ULL);
            }
            break;
        }
        eecp = (uint8_t)((legsup >> 8) & 0xFFU);
    }
}

/* ==========================================================================
 * USB Mass Storage (`usbdisk_create`) -> RotexOS `/dev/usbN` Block Device!
 * ========================================================================== */

#define MAX_USB_DISKS   4

struct rotex_usb_disk {
    usbdev_t                 *udev;
    int                       r3_disk_idx;
    struct blk_io_ring_entry *ring;
    uint8_t                  *io_buf;
};

static struct rotex_usb_disk g_usb_disks[MAX_USB_DISKS];
static int g_usb_disk_count = 0;

void usbdisk_create(usbdev_t *dev) {
    if (!dev || g_usb_disk_count >= MAX_USB_DISKS) return;
    usbmsc_inst_t *msc = MSC_INST(dev);
    if (!msc || msc->numblocks == 0 || msc->blocksize < 512) return;

    uint64_t ring_pa = 0;
    int64_t ring_va = r3_syscall5(SYS_ROTEX_ALLOC_DMA, 65536, 1, (uint64_t)&ring_pa, 0, 0);
    if (ring_va <= 0) return;
    memset((void *)ring_va, 0, 65536);

    struct blk_io_ring_entry *ring = (struct blk_io_ring_entry *)ring_va;
    uint8_t *data_va = (uint8_t *)(ring_va + 4096);
    ring[0].dma_vaddr = (uint64_t)data_va;
    ring[0].dma_paddr = ring_pa + 4096;

    /* Also register this DMA buffer in `g_regions` so `dma_coherent(data_va)` is true! */
    if (g_region_count < MAX_ADDR_REGIONS) {
        struct addr_region *r = &g_regions[g_region_count++];
        r->va_base = (uintptr_t)ring_va;
        r->pa_base = ring_pa;
        r->size    = 65536;
        r->used    = 65536;
        r->is_heap = true;
    }

    char dname[16] = { 'u', 's', 'b', (char)('0' + g_usb_disk_count), '\0' };
    uint64_t total_512 = ((uint64_t)msc->numblocks * (uint64_t)msc->blocksize) / 512ULL;

    int disk_idx = (int)r3_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_STORAGE,
                                    (uint64_t)dname, 512, total_512, (uint64_t)ring);
    if (disk_idx < 0) return;

    struct rotex_usb_disk *ud = &g_usb_disks[g_usb_disk_count++];
    ud->udev        = dev;
    ud->r3_disk_idx = disk_idx;
    ud->ring        = ring;
    ud->io_buf      = data_va;

    r3_log("Registered USB Mass Storage drive via libpayload usbmsc (/dev/usb*)");
}

void usbdisk_remove(usbdev_t *dev) {
    for (int i = 0; i < g_usb_disk_count; i++) {
        if (g_usb_disks[i].udev == dev) {
            g_usb_disks[i].udev = NULL;
        }
    }
}

static void service_usb_disks(void) {
    for (int i = 0; i < g_usb_disk_count; i++) {
        struct rotex_usb_disk *ud = &g_usb_disks[i];
        if (!ud->udev || !ud->ring) continue;

        if (__atomic_load_n(&ud->ring[0].status, __ATOMIC_ACQUIRE) == 1) {
            cbw_direction dir = (ud->ring[0].op == 1)
                              ? cbw_direction_data_out
                              : cbw_direction_data_in;
            int rc = 0;
            if (ud->ring[0].op == 0 || ud->ring[0].op == 1) {
                rc = readwrite_blocks_512(ud->udev,
                                          (int)ud->ring[0].lba,
                                          (int)ud->ring[0].sector_count,
                                          dir,
                                          ud->io_buf);
            }
            __atomic_store_n(&ud->ring[0].status, (rc == 0) ? 2U : 3U, __ATOMIC_RELEASE);
            r3_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_STORAGE,
                        (uint64_t)ud->r3_disk_idx, 1 /* complete_req */, 0, 0);
        }
    }
}

/* ==========================================================================
 * Keyboard Character Dispatch (`libpayload` PDCurses Keycodes -> ANSI TTY)
 * ========================================================================== */

static void push_tty_str(const char *s) {
    while (*s) {
        r3_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_INPUT, 1, (uint8_t)*s++, 0, 0);
    }
}

/* Satisfy libpayload optional weak hooks directly so no undefined weak GOT entries exist */
void usb_poll_prepare(void) {}

static struct usb_cauldron_broker *g_usb_broker = NULL;
static usbdev_t                   *g_usb_broker_devs[USB_IPC_SLOTS];

void usb_generic_create(usbdev_t *dev) {
    if (!dev || !dev->descriptor) return;
    const device_descriptor_t *dd = (const device_descriptor_t *)dev->descriptor;
    struct usb_device_desc_summary udev;
    memset(&udev, 0, sizeof(udev));
    udev.bus_id       = 1;
    udev.port_id      = (uint8_t)(dev->port >= 0 ? dev->port : 1);
    udev.speed        = (dev->speed == SUPER_SPEED || dev->speed == SUPER_SPEED_PLUS) ? 4
                      : (dev->speed == HIGH_SPEED) ? 3
                      : (dev->speed == FULL_SPEED) ? 2 : 1;
    udev.dev_class    = dd->bDeviceClass;
    udev.dev_subclass = dd->bDeviceSubClass;
    udev.dev_protocol = dd->bDeviceProtocol;
    udev.vendor_id    = dd->idVendor;
    udev.product_id   = dd->idProduct;
    r3_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_USB, (uint64_t)&udev, 0, 0, 0);
    if ((udev.vendor_id == 0x2357 && (udev.product_id == 0x0107 || udev.product_id == 0x0108)) ||
        (udev.vendor_id == 0x0bda && udev.product_id == 0x818b)) {
        r3_syscall5(0x100A /* SYS_ROTEX_LOAD_SYS */, (uint64_t)"/drivers/wn821n_wifi.sys", 0, 0, 0, 0);
    }
    printf("Attached USB %s device %04x:%04x (class=%02x:%02x:%02x) on port %d",
           (udev.speed == 4) ? "3.x SuperSpeed" : (udev.speed == 3) ? "2.0 HighSpeed"
         : (udev.speed == 2) ? "1.1 FullSpeed" : "1.0 LowSpeed",
           udev.vendor_id, udev.product_id,
           udev.dev_class, udev.dev_subclass, udev.dev_protocol,
           (int)udev.port_id);

    if (g_usb_broker) {
        for (int s = 0; s < USB_IPC_SLOTS; s++) {
            if (!g_usb_broker->devs[s].present) {
                struct usb_cauldron_dev_entry *e = &g_usb_broker->devs[s];
                memset(e, 0, sizeof(*e));
                g_usb_broker_devs[s] = dev;
                e->speed         = udev.speed;
                e->dev_class     = udev.dev_class;
                e->dev_subclass  = udev.dev_subclass;
                e->dev_protocol  = udev.dev_protocol;
                e->vendor_id     = udev.vendor_id;
                e->product_id    = udev.product_id;
                e->bcd_device    = dd->bcdDevice;
                uint8_t nep = 0;
                for (int k = 1; k < dev->num_endp && nep < 12; k++) {
                    e->ep_addr[nep] = (uint8_t)dev->endpoints[k].endpoint;
                    e->ep_type[nep] = (uint8_t)dev->endpoints[k].type;
                    e->ep_mps[nep]  = (uint16_t)dev->endpoints[k].maxpacketsize;
                    nep++;
                }
                e->num_endpoints = nep;
                __atomic_store_n(&e->present, 1, __ATOMIC_RELEASE);
                __atomic_add_fetch(&g_usb_broker->dev_count, 1, __ATOMIC_RELEASE);
                break;
            }
        }
    }
}

void usb_generic_remove(usbdev_t *dev) {
    if (!g_usb_broker) return;
    for (int s = 0; s < USB_IPC_SLOTS; s++) {
        if (g_usb_broker_devs[s] == dev) {
            g_usb_broker_devs[s] = NULL;
            g_usb_broker->devs[s].present = 0;
            g_usb_broker->devs[s].claimed = 0;
        }
    }
}

static endpoint_t *find_dev_ep(usbdev_t *dev, uint8_t ep_addr) {
    if (!dev) return NULL;
    for (int k = 1; k < dev->num_endp; k++) {
        if ((uint8_t)dev->endpoints[k].endpoint == ep_addr) return &dev->endpoints[k];
    }
    return NULL;
}

static void service_usb_broker_urbs(void) {
    if (!g_usb_broker) return;
    struct usb_cauldron_urb *u = &g_usb_broker->urb;
    if (__atomic_load_n(&u->status, __ATOMIC_ACQUIRE) != 1) return;

    int rc = -1;
    if (u->slot_idx < USB_IPC_SLOTS && g_usb_broker_devs[u->slot_idx]) {
        usbdev_t *dev = g_usb_broker_devs[u->slot_idx];
        if (u->op == USB_IPC_OP_CONTROL && dev->controller && dev->controller->control) {
            dev_req_t dr;
            uint8_t raw_dr[8] = {
                u->bmRequestType, u->bRequest,
                (uint8_t)(u->wValue & 0xFF), (uint8_t)(u->wValue >> 8),
                (uint8_t)(u->wIndex & 0xFF), (uint8_t)(u->wIndex >> 8),
                (uint8_t)(u->length & 0xFF), (uint8_t)(u->length >> 8),
            };
            memcpy(&dr, raw_dr, 8);
            direction_t dir = (u->bmRequestType & 0x80U) ? IN : OUT;
            rc = dev->controller->control(dev, dir, sizeof(dr), &dr,
                                          (int)u->length, (u8 *)(uintptr_t)u->data_va);
        } else if (u->op == USB_IPC_OP_BULK_IN || u->op == USB_IPC_OP_BULK_OUT) {
            endpoint_t *ep = find_dev_ep(dev, u->ep_addr);
            if (ep && dev->controller) {
                if (u->timeout_us > 0 && dev->controller->bulk_timeout) {
                    rc = dev->controller->bulk_timeout(ep, (int)u->length,
                                                       (u8 *)(uintptr_t)u->data_va,
                                                       (int)u->timeout_us);
                } else if (dev->controller->bulk) {
                    rc = dev->controller->bulk(ep, (int)u->length,
                                               (u8 *)(uintptr_t)u->data_va, 0);
                }
            }
        }
    }
    u->actual_or_rc = rc;
    __atomic_store_n(&u->status, (rc >= 0) ? 2U : 3U, __ATOMIC_RELEASE);
}

static void drain_usb_keyboard(void) {
    if (!g_usb_kbd_in || !g_usb_kbd_in->havekey || !g_usb_kbd_in->getchar) return;
    while (g_usb_kbd_in->havekey()) {
        int ch = g_usb_kbd_in->getchar();
        if (ch <= 0) continue;

        if (ch > 0 && ch < 0x80) {
            r3_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_INPUT, 1, (uint64_t)ch, 0, 0);
        } else {
            switch (ch) {
                case KEY_ENTER:
                case PADENTER:  push_tty_str("\n"); break;
                case KEY_UP:    push_tty_str("\033[A"); break;
                case KEY_DOWN:  push_tty_str("\033[B"); break;
                case KEY_RIGHT: push_tty_str("\033[C"); break;
                case KEY_LEFT:  push_tty_str("\033[D"); break;
                case KEY_HOME:  push_tty_str("\033[H"); break;
                case KEY_END:   push_tty_str("\033[F"); break;
                case KEY_DC:    push_tty_str("\033[3~"); break;
                default: break;
            }
        }
    }
}

/* ==========================================================================
 * Main Ring-3 `libpayload` USB Orchestrator Entry Point
 * ========================================================================== */

static int lp_usb_driver_main(void) {
    /* Pre-allocate initial 2 MiB DMA32 pool */
    alloc_new_dma_chunk(DMA_CHUNK_BYTES);

    g_usb_broker = (struct usb_cauldron_broker *)dma_memalign(64, sizeof(*g_usb_broker));
    if (g_usb_broker) {
        memset(g_usb_broker, 0, sizeof(*g_usb_broker));
        g_usb_broker->magic = 0x55534242U;
        r3_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_USB_IPC, (uint64_t)g_usb_broker, 0, 0, 0);
    }

    g_pci_total = r3_syscall5(SYS_ROTEX_PCI_QUERY, (uint64_t)g_pci_cache, 128, 0, 0, 0);
    if (g_pci_total > 128) g_pci_total = 128;

    int hc_count = 0;

    /* Pass 1: Initialize USB 3.x xHCI (`0C:03.30`) and USB 2.0 EHCI (`0C:03.20`) first
     * so high-speed / superspeed controllers claim shared ports before companion HCs! */
    for (int pass = 0; pass < 2; pass++) {
        for (int64_t i = 0; i < g_pci_total; i++) {
            struct rotex_pci_dev_info *d = &g_pci_cache[i];
            if (d->class_code != 0x0C || d->subclass != 0x03) continue;

            if (pass == 0 && d->prog_if != 0x30 && d->prog_if != 0x20) continue;
            if (pass == 1 && d->prog_if != 0x10 && d->prog_if != 0x00) continue;

            uint16_t bdf = ((uint16_t)d->bus << 8) | ((uint16_t)d->slot << 3) | d->func;
            pcidev_t pdev = PCI_DEV(d->bus, d->slot, d->func);

            /* Enable Memory Space + I/O Space + Bus Master */
            u16 cmd = pci_read_config16(pdev, PCI_COMMAND);
            pci_write_config16(pdev, PCI_COMMAND, cmd | PCI_COMMAND_MASTER | PCI_COMMAND_MEMORY | PCI_COMMAND_IO);

            hci_t *hc = NULL;
            if (d->prog_if == 0x30 && d->bar_phys[0]) {
                size_t bsz = d->bar_size[0] ? (size_t)d->bar_size[0] : 0x10000;
                void *mmio = register_mmio_region(d->bar_phys[0], bsz);
                if (!mmio) continue;

                xhci_bios_handoff((volatile uint8_t *)mmio, bsz);
                /* Call `xhci_init(64bit_bar_phys)` directly — bypasses `xhci_pci_init` 32-bit BAR check! */
                hc = xhci_init((unsigned long)d->bar_phys[0]);
                if (hc) {
                    hc->pcidev = pdev;
                    r3_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_USB, (uint64_t)"libpayload-xhci", bdf, 0, 0);
                    r3_log("Bound xHCI USB 3.x Host Controller via coreboot libpayload (64-bit BAR ready)");
                    hc_count++;
                }
            } else if (d->prog_if == 0x20 && d->bar_phys[0]) {
                size_t bsz = d->bar_size[0] ? (size_t)d->bar_size[0] : 0x10000;
                void *mmio = register_mmio_region(d->bar_phys[0], bsz);
                if (!mmio) continue;

                ehci_bios_handoff((uint32_t)i, (volatile uint8_t *)mmio);
                hc = ehci_init((unsigned long)d->bar_phys[0]);
                if (hc) {
                    hc->pcidev = pdev;
                    r3_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_USB, (uint64_t)"libpayload-ehci", bdf, 0, 0);
                    r3_log("Bound EHCI USB 2.0 Host Controller via coreboot libpayload");
                    hc_count++;
                }
            } else if (d->prog_if == 0x10 && d->bar_phys[0]) {
                size_t bsz = d->bar_size[0] ? (size_t)d->bar_size[0] : 0x10000;
                if (!register_mmio_region(d->bar_phys[0], bsz)) continue;
                hc = ohci_init((unsigned long)d->bar_phys[0]);
                if (hc) {
                    hc->pcidev = pdev;
                    r3_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_USB, (uint64_t)"libpayload-ohci", bdf, 0, 0);
                    r3_log("Bound OHCI USB 1.1 Host Controller via coreboot libpayload");
                    hc_count++;
                }
            } else if (d->prog_if == 0x00) {
                hc = uhci_pci_init(pdev);
                if (hc) {
                    r3_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_USB, (uint64_t)"libpayload-uhci", bdf, 0, 0);
                    r3_log("Bound UHCI USB 1.1 Host Controller via coreboot libpayload");
                    hc_count++;
                }
            }
        }
    }

    if (hc_count == 0) {
        r3_log("libpayload USB core initialized (0 PCI USB host controllers attached)");
        return 0;
    }

    /* Run initial `usb_poll()` sweeps so root hubs, external USB hubs, USB keyboards,
     * and USB flash drives finish enumeration immediately during boot! */
    for (int sweep = 0; sweep < 6; sweep++) {
        usb_poll();
        drain_usb_keyboard();
        service_usb_disks();
        service_usb_broker_urbs();
        r3_sleep_ns(15000000ULL); /* 15 ms */
    }

    /* Continuous Ring-3 USB polling & Mass Storage / Wi-Fi URB I/O daemon */
    uint64_t iter = 0;
    for (;;) {
        /* Poll USB HID interrupt queues, Hub hotplug events & Broker URBs */
        usb_poll();
        drain_usb_keyboard();
        service_usb_disks();
        service_usb_broker_urbs();

        /* Fast 1 ms turnaround when a Wi-Fi / USB URB is active, 5 ms idle */
        bool urb_busy = g_usb_broker && (__atomic_load_n(&g_usb_broker->urb.status, __ATOMIC_RELAXED) == 1);
        r3_sleep_ns(urb_busy ? 500000ULL : ((iter++ & 3ULL) == 0 ? 6000000ULL : 4000000ULL));
    }
}

int __rotex_lp_usb_entry(void) __attribute__((used));
int __rotex_lp_usb_entry(void) {
    return lp_usb_driver_main();
}

void __rotex_lp_usb_exit(int rc) __attribute__((noreturn, used));
void __rotex_lp_usb_exit(int rc) {
    r3_syscall5(__NR_exit, (uint64_t)rc, 0, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}

__asm__(
    ".section .text.entry, \"ax\", @progbits\n"
    ".globl _start\n"
    ".type _start, @function\n"
    "_start:\n"
    "    xorq %rbp, %rbp\n"
    "    andq $-16, %rsp\n"
    "    call __rotex_lp_usb_entry\n"
    "    movl %eax, %edi\n"
    "    call __rotex_lp_usb_exit\n"
    "    ud2\n"
    ".previous\n"
);
