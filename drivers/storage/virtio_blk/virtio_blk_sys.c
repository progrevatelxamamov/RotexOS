/*
 * RotexOS - `virtio_blk.sys` Ring-3 VirtIO Block Storage Driver (Legacy & Transitional)
 *
 * Supports PCI Vendor `0x1AF4`, Device `0x1001` (VirtIO Block) so Arch Linux
 * virtual disks (`-drive file=arch.img,if=virtio`) mount effortlessly!
 */

#include <rotex_drv_sdk.h>

struct __attribute__((packed)) vring_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

struct __attribute__((packed)) vring_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[64];
};

struct __attribute__((packed)) vring_used_elem {
    uint32_t id;
    uint32_t len;
};

struct __attribute__((packed)) vring_used {
    uint16_t flags;
    uint16_t idx;
    struct vring_used_elem ring[64];
};

struct __attribute__((packed)) virtio_blk_outhdr {
    uint32_t type;
    uint32_t ioprio;
    uint64_t sector;
};

int virtio_blk_main(void) {
    struct rotex_pci_dev_info devs[64];
    int64_t total = drv_pci_query(devs, 64);

    for (int64_t i = 0; i < total && i < 64; i++) {
        if (devs[i].vendor_id != 0x1AF4 || devs[i].device_id != 0x1001) continue;
        if (!(devs[i].bar_flags[0] & 1U)) continue;

        uint16_t io = (uint16_t)devs[i].bar_phys[0];
        drv_outb(io + 0x12, 0x00); /* Reset */
        drv_outb(io + 0x12, 0x01 | 0x02); /* ACKNOWLEDGE | DRIVER */
        uint32_t feat = drv_inl(io + 0x00);
        drv_outl(io + 0x04, feat & 0);

        drv_outw(io + 0x0E, 0); /* Queue 0 */
        uint16_t qsz = drv_inw(io + 0x0C);
        if (qsz == 0) continue;

        uint64_t dma_pa = 0;
        uint8_t *dma_va = drv_alloc_dma(24576, true, &dma_pa);
        if (!dma_va) continue;
        drv_memset(dma_va, 0, 24576);

        drv_outl(io + 0x08, (uint32_t)(dma_pa >> 12));
        drv_outb(io + 0x12, 0x01 | 0x02 | 0x04); /* DRIVER_OK */

        uint64_t cap_lo = drv_inl(io + 0x14);
        uint64_t cap_hi = drv_inl(io + 0x18);
        uint64_t sectors = (cap_hi << 32) | cap_lo;
        if (sectors == 0) continue;

        drv_log("virtio_blk.sys", "Bound Ring-3 VirtIO-Block disk (/dev/vda)");

        struct vring_desc  *desc  = (struct vring_desc *)(dma_va + 0);
        struct vring_avail *avail = (struct vring_avail *)(dma_va + 16 * qsz);
        volatile struct vring_used *used =
            (volatile struct vring_used *)(dma_va + (((16U * qsz + 6U + 2U * qsz) + 4095U) & ~4095U));

        struct virtio_blk_outhdr *hdr = (struct virtio_blk_outhdr *)(dma_va + 0x3000);
        volatile uint8_t *status_byte = dma_va + 0x3100;
        struct blk_io_ring_entry *ring = (struct blk_io_ring_entry *)(dma_va + 0x3200);
        ring[0].dma_vaddr = (uint64_t)(dma_va + 0x4000);
        ring[0].dma_paddr = dma_pa + 0x4000;

        int disk_idx = (int)drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER,
                                         SUBSYS_STORAGE, (uint64_t)"vda",
                                         512, sectors, (uint64_t)ring);
        if (disk_idx < 0) continue;

        int64_t child = drv_syscall5(57 /* __NR_fork */, 0, 0, 0, 0, 0);
        if (child == 0) {
            drv_sleep_ms(10);
            drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_STORAGE, (uint64_t)disk_idx, 2, 0, 0);
            drv_exit(0);
        }

        uint16_t last_used = 0;
        for (;;) {
            drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_STORAGE, (uint64_t)disk_idx, 0, 500, 0);
            if (__atomic_load_n(&ring[0].status, __ATOMIC_ACQUIRE) == 1) {
                bool wr = (ring[0].op == 1);
                hdr->type   = wr ? 1 : 0;
                hdr->ioprio = 0;
                hdr->sector = ring[0].lba;
                *status_byte = 0xFF;

                desc[0].addr  = dma_pa + 0x3000;
                desc[0].len   = sizeof(*hdr);
                desc[0].flags = 1; /* NEXT */
                desc[0].next  = 1;

                desc[1].addr  = ring[0].dma_paddr;
                desc[1].len   = ring[0].sector_count * 512U;
                desc[1].flags = 1 | (wr ? 0 : 2); /* NEXT | WRITE(if host writes into RAM) */
                desc[1].next  = 2;

                desc[2].addr  = dma_pa + 0x3100;
                desc[2].len   = 1;
                desc[2].flags = 2; /* WRITE */
                desc[2].next  = 0;

                avail->ring[avail->idx % qsz] = 0;
                __asm__ volatile("" ::: "memory");
                avail->idx++;
                drv_outw(io + 0x10, 0); /* Queue Notify */

                while (used->idx == last_used) drv_pause();
                last_used = used->idx;
                (void)drv_inb(io + 0x13);

                __atomic_store_n(&ring[0].status, (*status_byte == 0) ? 2U : 3U, __ATOMIC_RELEASE);
                drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_STORAGE, (uint64_t)disk_idx, 1, 0, 0);
            }
        }
    }
    return 0;
}

ROTEX_SYS_DRIVER_ENTRY(virtio_blk_main)
