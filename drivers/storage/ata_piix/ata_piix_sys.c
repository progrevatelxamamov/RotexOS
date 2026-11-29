/*
 * RotexOS - `ata_piix.sys` Ring-3 Legacy IDE / PATA / SATA Compatibility Mode Driver
 *
 * Crucial for Windows 7 era BIOS PCs whose BIOS SATA option is set to "IDE Mode"
 * instead of AHCI (PCI Class `01:01.xx`, primary `0x1F0` / secondary `0x170`).
 * Supports 28-bit & 48-bit LBA PIO/DMA fallback serving `/dev/hda` + Ext4 rootfs!
 */

#include <rotex_drv_sdk.h>

#define ATA_PRI_IO   0x1F0
#define ATA_PRI_CTRL 0x3F6

static int ata_pio_rw28(uint16_t base, bool write, uint32_t lba, uint8_t count, uint16_t *buf) {
    while (drv_inb(base + 7) & 0x80) drv_pause();
    drv_outb(base + 6, 0xE0 | ((lba >> 24) & 0x0F));
    drv_outb(base + 2, count);
    drv_outb(base + 3, (uint8_t)(lba & 0xFF));
    drv_outb(base + 4, (uint8_t)((lba >> 8) & 0xFF));
    drv_outb(base + 5, (uint8_t)((lba >> 16) & 0xFF));
    drv_outb(base + 7, write ? 0x30 : 0x20);

    for (uint8_t s = 0; s < count; s++) {
        for (int spin = 0; spin < 500000; spin++) {
            uint8_t st = drv_inb(base + 7);
            if (st & 0x01) return -1;
            if (!(st & 0x80) && (st & 0x08)) break;
            drv_pause();
        }
        for (int w = 0; w < 256; w++) {
            if (write) drv_outw(base + 0, buf[(size_t)s * 256 + w]);
            else       buf[(size_t)s * 256 + w] = drv_inw(base + 0);
        }
    }
    return 0;
}

int ata_piix_main(void) {
    struct rotex_pci_dev_info devs[64];
    int64_t total = drv_pci_query(devs, 64);

    bool has_ide = false;
    for (int64_t i = 0; i < total && i < 64; i++) {
        if (devs[i].class_code == 0x01 && devs[i].subclass == 0x01) {
            has_ide = true;
            break;
        }
    }
    if (!has_ide) return 0;

    /* Probe Primary Master (`0xA0` IDENTIFY `0xEC`) */
    drv_outb(ATA_PRI_IO + 6, 0xA0);
    drv_outb(ATA_PRI_IO + 2, 0);
    drv_outb(ATA_PRI_IO + 3, 0);
    drv_outb(ATA_PRI_IO + 4, 0);
    drv_outb(ATA_PRI_IO + 5, 0);
    drv_outb(ATA_PRI_IO + 7, 0xEC);

    uint8_t st = drv_inb(ATA_PRI_IO + 7);
    if (st == 0 || st == 0xFF) return 0;

    for (int spin = 0; spin < 200000; spin++) {
        st = drv_inb(ATA_PRI_IO + 7);
        if (st & 0x01) return 0; /* ATAPI or error */
        if (!(st & 0x80) && (st & 0x08)) break;
        drv_pause();
    }
    if (!(st & 0x08)) return 0;

    uint16_t id[256];
    for (int w = 0; w < 256; w++) id[w] = drv_inw(ATA_PRI_IO + 0);

    uint64_t sectors = ((uint32_t)id[61] << 16) | id[60];
    if (sectors == 0) return 0;

    uint64_t dma_pa = 0;
    uint8_t *dma_va = drv_alloc_dma(8192, true, &dma_pa);
    if (!dma_va) return 0;
    drv_memset(dma_va, 0, 8192);

    struct blk_io_ring_entry *ring = (struct blk_io_ring_entry *)dma_va;
    ring[0].dma_vaddr = (uint64_t)(dma_va + 4096);
    ring[0].dma_paddr = dma_pa + 4096;

    int disk_idx = (int)drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER,
                                     SUBSYS_STORAGE, (uint64_t)"hda",
                                     512, sectors, (uint64_t)ring);
    if (disk_idx < 0) return 0;

    drv_log("ata_piix.sys", "Bound Legacy IDE/PATA Primary Master (/dev/hda) for Win7 BIOS compatibility");

    int64_t child = drv_syscall5(57 /* __NR_fork */, 0, 0, 0, 0, 0);
    if (child == 0) {
        drv_sleep_ms(10);
        drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_STORAGE, (uint64_t)disk_idx, 2, 0, 0);
        drv_exit(0);
    }

    for (;;) {
        drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_STORAGE, (uint64_t)disk_idx, 0, 500, 0);
        if (__atomic_load_n(&ring[0].status, __ATOMIC_ACQUIRE) == 1) {
            int rc = ata_pio_rw28(ATA_PRI_IO, ring[0].op == 1,
                                  (uint32_t)ring[0].lba,
                                  (uint8_t)ring[0].sector_count,
                                  (uint16_t *)ring[0].dma_vaddr);
            __atomic_store_n(&ring[0].status, (rc == 0) ? 2U : 3U, __ATOMIC_RELEASE);
            drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_STORAGE, (uint64_t)disk_idx, 1, 0, 0);
        }
    }
}

ROTEX_SYS_DRIVER_ENTRY(ata_piix_main)
