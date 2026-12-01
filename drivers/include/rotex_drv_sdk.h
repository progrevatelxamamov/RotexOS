/*
 * RotexOS - Ring-3 `.sys` Driver SDK & Linux Driver Compatibility Layer (`lkcompat`)
 *
 * Every `.sys` hardware driver includes this header, compiles as a freestanding
 * PIE ELF64 binary (`-fPIE -pie`), and runs in Ring 3 (`CPL=3`, `IOPL=3`) inside
 * the Shared Ring-3 Cauldron (`0x00007F8000000000+`).
 */

#ifndef ROTEX_DRV_SDK_H
#define ROTEX_DRV_SDK_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* RotexOS Ring-3 `.sys` Driver Syscall Numbers */
#define SYS_ROTEX_DRV_LOG           0x1000
#define SYS_ROTEX_PCI_QUERY         0x1001
#define SYS_ROTEX_PCI_CFG_RW        0x1002
#define SYS_ROTEX_MAP_MMIO          0x1003
#define SYS_ROTEX_ALLOC_DMA         0x1004
#define SYS_ROTEX_IRQ_SUBSCRIBE     0x1005
#define SYS_ROTEX_IRQ_WAIT          0x1006
#define SYS_ROTEX_SUBSYS_REGISTER   0x1007
#define SYS_ROTEX_SUBSYS_OP         0x1008
#define SYS_ROTEX_PCI_ENABLE_MSI    0x1009
#define SYS_ROTEX_LOAD_SYS_MODULE   0x100A

/* Standard Linux ABI Syscalls usable directly from Ring-3 `.sys` drivers */
#define __NR_sched_yield            24
#define __NR_nanosleep              35
#define __NR_exit                   60

/* Subsystem IDs */
#define SUBSYS_STORAGE              1
#define SUBSYS_VIDEO                2
#define SUBSYS_USB                  3
#define SUBSYS_NET                  4
#define SUBSYS_AUDIO                5
#define SUBSYS_INPUT                6
#define SUBSYS_CHAR                 7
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

/* Cache modes for `drv_map_mmio` */
#define DRV_CACHE_WB                0
#define DRV_CACHE_UC                1
#define DRV_CACHE_WC                2

/* Input event constants (Linux evdev compatible) */
#define EV_SYN                      0x00
#define EV_KEY                      0x01
#define EV_REL                      0x02
#define SYN_REPORT                  0x00
#define REL_X                       0x00
#define REL_Y                       0x01
#define BTN_LEFT                    0x110
#define BTN_RIGHT                   0x111
#define BTN_MIDDLE                  0x112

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
    volatile uint32_t status;   /* 0=free, 1=pending, 2=done, 3=error */
    uint32_t          op;       /* 0=READ, 1=WRITE, 2=FLUSH */
    uint64_t          lba;
    uint32_t          sector_count;
    uint32_t          reserved;
    uint64_t          dma_vaddr;
    uint64_t          dma_paddr;
};

struct video_display_info {
    uint64_t fb_phys;
    void    *fb_virt;
    uint64_t fb_ring3_pot_va;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint16_t bpp;
    uint32_t fourcc;
    char     driver_name[32];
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

struct net_nic_registration {
    char     name[16];
    uint8_t  mac[6];
    uint16_t mtu;
    uint64_t tx_ring_va;
    uint64_t rx_ring_va;
};

struct audio_pcm_ring {
    volatile uint64_t write_pos;
    volatile uint64_t read_pos;
    uint32_t          sample_rate;
    uint16_t          channels;
    uint16_t          bits;
    uint32_t          buffer_bytes;
    uint64_t          pcm_va;
    uint64_t          pcm_pa;
};

/* Raw AMD64 SYSCALL helpers */
static inline int64_t drv_syscall5(uint64_t nr, uint64_t a1, uint64_t a2,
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

static inline int64_t drv_syscall2(uint64_t nr, uint64_t a1, uint64_t a2) {
    return drv_syscall5(nr, a1, a2, 0, 0, 0);
}

/* Ring-3 Port I/O (permitted via IOPL=3 in RFLAGS for `.sys` driver cauldron!) */
static inline void drv_outb(uint16_t port, uint8_t val) {
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}
static inline void drv_outw(uint16_t port, uint16_t val) {
    __asm__ volatile("outw %0, %1" : : "a"(val), "Nd"(port));
}
static inline void drv_outl(uint16_t port, uint32_t val) {
    __asm__ volatile("outl %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint8_t drv_inb(uint16_t port) {
    uint8_t v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline uint16_t drv_inw(uint16_t port) {
    uint16_t v;
    __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline uint32_t drv_inl(uint16_t port) {
    uint32_t v;
    __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void drv_io_wait(void) {
    __asm__ volatile("outb %%al, $0x80" : : "a"(0));
}

static inline void drv_pause(void) {
    __asm__ volatile("pause" ::: "memory");
}

static inline void drv_sleep_ms(uint64_t ms) {
    struct { int64_t s; int64_t ns; } ts = {
        (int64_t)(ms / 1000ULL),
        (int64_t)((ms % 1000ULL) * 1000000ULL)
    };
    drv_syscall2(__NR_nanosleep, (uint64_t)&ts, 0);
}

static inline void drv_yield(void) {
    drv_syscall2(__NR_sched_yield, 0, 0);
}

static inline __attribute__((noreturn)) void drv_exit(int code) {
    drv_syscall2(__NR_exit, (uint64_t)code, 0);
    for (;;) drv_pause();
}

static inline void drv_log(const char *drv_name, const char *msg) {
    drv_syscall2(SYS_ROTEX_DRV_LOG, (uint64_t)drv_name, (uint64_t)msg);
}

static inline int64_t drv_pci_query(struct rotex_pci_dev_info *buf, size_t max_devs) {
    return drv_syscall2(SYS_ROTEX_PCI_QUERY, (uint64_t)buf, max_devs);
}

static inline uint32_t drv_pci_read(uint32_t pci_idx, uint16_t off, uint8_t width) {
    return (uint32_t)drv_syscall5(SYS_ROTEX_PCI_CFG_RW, pci_idx, off, width, 0, 0);
}

static inline void drv_pci_write(uint32_t pci_idx, uint16_t off, uint8_t width, uint32_t val) {
    drv_syscall5(SYS_ROTEX_PCI_CFG_RW, pci_idx, off, width, 1, val);
}

static inline void drv_pci_enable_busmaster(uint16_t bdf) {
    (void)bdf;
}

static inline void *drv_map_mmio(uint64_t phys, size_t size, int cache_mode) {
    int64_t va = drv_syscall5(SYS_ROTEX_MAP_MMIO, phys, size, (uint64_t)cache_mode, 0, 0);
    return (va > 0) ? (void *)va : NULL;
}

static inline void *drv_alloc_dma(size_t size, bool dma32, uint64_t *out_phys) {
    int64_t va = drv_syscall5(SYS_ROTEX_ALLOC_DMA, size, dma32 ? 1 : 0, (uint64_t)out_phys, 0, 0);
    return (va > 0) ? (void *)va : NULL;
}

static inline int drv_irq_subscribe_isa(uint8_t isa_irq) {
    return (int)drv_syscall2(SYS_ROTEX_IRQ_SUBSCRIBE, isa_irq, 0);
}

static inline int drv_irq_subscribe_pci(uint32_t pci_idx) {
    return (int)drv_syscall2(SYS_ROTEX_IRQ_SUBSCRIBE, 0xFF, pci_idx);
}

static inline int drv_irq_wait(int slot, uint64_t timeout_ms) {
    return (int)drv_syscall2(SYS_ROTEX_IRQ_WAIT, (uint64_t)slot, timeout_ms);
}

static inline void drv_memset(void *s, int c, size_t n) {
    uint8_t *p = s;
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)c;
}

static inline void drv_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = dst;
    const uint8_t *s = src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static inline void drv_strcpy(char *dst, const char *src) {
    while ((*dst++ = *src++) != '\0') {}
}

/* ==========================================================================
 * Linux Kernel Driver Compatibility Layer (`lkcompat` for ported Linux drivers)
 * ========================================================================== */

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint64_t dma_addr_t;

#define PCI_ANY_ID 0xFFFFU

struct pci_device_id {
    uint32_t vendor, device;
    uint32_t subvendor, subdevice;
    uint32_t class_val, class_mask;
    uint64_t driver_data;
};

struct pci_dev {
    uint32_t pci_index;
    struct rotex_pci_dev_info info;
    void *drvdata;
};

struct pci_driver {
    const char *name;
    const struct pci_device_id *id_table;
    int  (*probe)(struct pci_dev *dev, const struct pci_device_id *id);
    void (*remove)(struct pci_dev *dev);
};

static inline void __iomem_write32(uint32_t v, volatile void *addr) {
    *(volatile uint32_t *)addr = v;
}
static inline uint32_t __iomem_read32(const volatile void *addr) {
    return *(const volatile uint32_t *)addr;
}
#define writel(v, a) __iomem_write32((v), (a))
#define readl(a)     __iomem_read32((a))

static inline void *pci_iomap(struct pci_dev *pdev, int bar, size_t maxlen) {
    uint64_t pa = pdev->info.bar_phys[bar];
    uint64_t sz = pdev->info.bar_size[bar];
    if (!pa || !sz) return NULL;
    if (maxlen && maxlen < sz) sz = maxlen;
    return drv_map_mmio(pa, (size_t)sz, DRV_CACHE_UC);
}

static inline void *dma_alloc_coherent(struct pci_dev *pdev, size_t size,
                                       dma_addr_t *dma_handle, int gfp) {
    (void)pdev; (void)gfp;
    return drv_alloc_dma(size, true, dma_handle);
}

static inline int pci_register_driver(struct pci_driver *drv) {
    struct rotex_pci_dev_info devs[64];
    int64_t count = drv_pci_query(devs, 64);
    int bound = 0;

    for (int64_t i = 0; i < count && i < 64; i++) {
        for (const struct pci_device_id *id = drv->id_table; id && (id->vendor || id->class_val); id++) {
            bool v_ok = (id->vendor == PCI_ANY_ID || id->vendor == devs[i].vendor_id);
            bool d_ok = (id->device == PCI_ANY_ID || id->device == devs[i].device_id);
            uint32_t dev_cls = ((uint32_t)devs[i].class_code << 16) |
                               ((uint32_t)devs[i].subclass << 8) |
                               devs[i].prog_if;
            bool c_ok = (id->class_mask == 0) || ((dev_cls & id->class_mask) == id->class_val);

            if (v_ok && d_ok && c_ok) {
                struct pci_dev pdev;
                pdev.pci_index = (uint32_t)i;
                pdev.info = devs[i];
                pdev.drvdata = NULL;
                if (drv->probe(&pdev, id) == 0) {
                    bound++;
                }
                break;
            }
        }
    }
    return bound;
}

/* Entry point macro for every `.sys` Ring-3 module
 * Note: ELF entry enters with `(rsp % 16) == 0`; `and $-16, %rsp` + `call` ensures
 * standard SysV AMD64 `(rsp % 16) == 8` inside `fn_name` so GCC `-O2` SSE `movaps`
 * stack spills never trigger `#GP`! */
#define ROTEX_SYS_DRIVER_ENTRY(fn_name) \
    int fn_name(void); \
    void __rotex_sys_exit_stub(int rc) __attribute__((noreturn, used)); \
    void __rotex_sys_exit_stub(int rc) { \
        drv_exit(rc); \
    } \
    __asm__( \
        ".section .text.entry, \"ax\", @progbits\n" \
        ".globl _start\n" \
        ".type _start, @function\n" \
        "_start:\n" \
        "    xorq %rbp, %rbp\n" \
        "    andq $-16, %rsp\n" \
        "    call " #fn_name "\n" \
        "    movl %eax, %edi\n" \
        "    call __rotex_sys_exit_stub\n" \
        "    ud2\n" \
        ".previous\n" \
    );

#endif /* ROTEX_DRV_SDK_H */
