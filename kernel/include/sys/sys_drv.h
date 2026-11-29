/*
 * RotexOS - `.sys` Ring-3 Driver Framework & Linux Driver Compatibility Layer
 *
 * Architectural cornerstone:
 *   - Built-in ACPI (`uACPI`) lives inside the kernel.
 *   - ALL other drivers (`ahci.sys`, `nvme.sys`, `xhci.sys`, `ehci.sys`,
 *     `gop_drm.sys`, `virtio_gpu.sys`, `e1000.sys`, `rtl8169.sys`, `hda.sys`,
 *     `ac97.sys`, `ps2.sys`, `usb_hid.sys`, etc.) are compiled into standalone
 *     ELF64 `.sys` files!
 *   - When loaded (from Limine boot modules or `/lib/drivers/` `.sys` files on the Arch
 *     disk), `.sys` drivers are mapped into the Shared Ring-3 Pot (`PML4[255]`)
 *     and execute in Ring 3 (`CPL=3`, `IOPL=3`) inside the unified Ring-3 driver
 *     host, communicating with hardware via mapped MMIO/DMA apertures and
 *     with kernel subsystems via dedicated fast driver syscalls (`SYS_ROTEX_*`).
 *   - Also provides a Linux `pci_driver` / `module_init` compatibility shim
 *     (`lkcompat`) so ported Linux drivers can bind PCI devices seamlessly.
 */

#ifndef ROTEX_SYS_DRV_H
#define ROTEX_SYS_DRV_H

#include <rotex/types.h>
#include <rotex/list.h>
#include <sched/sched.h>

#define ROTEX_SYS_MAGIC     0x5359535845544F52ULL /* "ROTEXSYS" */
#define ROTEX_SYS_ABI_VER   1

/* RotexOS native Ring-3 `.sys` driver system calls (0x1000+ range) */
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
#define SYS_ROTEX_LKCOMPAT_CALL     0x100B

/* Driver class categories */
typedef enum {
    DRV_CLASS_STORAGE   = 1,
    DRV_CLASS_VIDEO     = 2,
    DRV_CLASS_USB       = 3,
    DRV_CLASS_NET       = 4,
    DRV_CLASS_AUDIO     = 5,
    DRV_CLASS_INPUT     = 6,
    DRV_CLASS_CHAR      = 7,
    DRV_CLASS_LINUX_MOD = 8,
} drv_class_t;

/* PCI device info shared with Ring-3 `.sys` drivers */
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

/* Metadata header embedded in `.rotex_sys_hdr` section of every `.sys` file */
struct rotex_sys_header {
    uint64_t magic;             /* ROTEX_SYS_MAGIC */
    uint32_t abi_version;       /* ROTEX_SYS_ABI_VER */
    uint32_t drv_class;         /* drv_class_t */
    char     name[32];          /* e.g., "nvme.sys" */
    char     description[64];
    uint64_t entry_offset;      /* Ring-3 driver_main() virtual address */
};

/* Loaded `.sys` module descriptor */
struct loaded_sys_module {
    struct list_head  node;
    char              name[64];
    char              path[128];
    drv_class_t       drv_class;
    virt_addr_t       load_base;
    size_t            load_size;
    virt_addr_t       entry_rip;
    process_t        *host_proc;
    thread_t         *main_thread;
    bool              running;
};

struct limine_module_response;

void sys_driver_manager_init(void);
void pci_enumerate_all(void);
size_t pci_get_devices(const struct rotex_pci_dev_info **out_devs);

/* Load all `.sys` drivers supplied via Limine boot modules or VFS `/lib/drivers/` */
int  sys_load_boot_modules(struct limine_module_response *mod_resp);
int  sys_load_driver_from_bytes(const char *name, const void *elf_data, size_t size);
int  sys_load_driver_from_vfs(const char *vfs_path);

/* Dispatch Ring-3 `.sys` driver hyper-syscalls (`0x1000..0x10FF`) */
int64_t rotex_driver_syscall(uint64_t nr, uint64_t a1, uint64_t a2,
                             uint64_t a3, uint64_t a4, uint64_t a5);

/* Format `/proc/modules` dynamically from loaded Ring-3 `.sys` driver list */
int sys_drv_format_proc_modules(char *buf, size_t max_len);

#endif /* ROTEX_SYS_DRV_H */
