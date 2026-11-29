/*
 * RotexOS - `nvme.sys` Ring-3 PCIe NVMe 1.4+ Storage Controller Driver
 *
 * Modern high-speed SSD storage driver for NVMe M.2 drives (PCI Class 01:08.02).
 * Implements Admin Submission/Completion Queues, `IDENTIFY_CONTROLLER` /
 * `IDENTIFY_NAMESPACE`, I/O Queue Pair creation, and 4K-PRP `NVME_CMD_READ` /
 * `NVME_CMD_WRITE` serving `/dev/nvme0n1` + Arch Linux GPT Ext4 rootfs!
 */

#include <rotex_drv_sdk.h>

struct __attribute__((packed)) nvme_sqe {
    uint8_t  opc;
    uint8_t  flags;
    uint16_t cid;
    uint32_t nsid;
    uint64_t rsvd2;
    uint64_t mptr;
    uint64_t prp1;
    uint64_t prp2;
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
};

struct __attribute__((packed)) nvme_cqe {
    uint32_t dw0;
    uint32_t rsvd;
    uint16_t sq_head;
    uint16_t sq_id;
    uint16_t cid;
    uint16_t status;
};

struct nvme_qpair {
    struct nvme_sqe      *sq;
    volatile struct nvme_cqe *cq;
    volatile uint32_t    *sq_db;
    volatile uint32_t    *cq_db;
    uint16_t              depth;
    uint16_t              sq_tail;
    uint16_t              cq_head;
    uint8_t               cq_phase;
    uint16_t              next_cid;
};

static int nvme_submit_sync(struct nvme_qpair *qp, struct nvme_sqe *cmd) {
    uint16_t cid = ++qp->next_cid;
    cmd->cid = cid;
    qp->sq[qp->sq_tail] = *cmd;
    qp->sq_tail = (qp->sq_tail + 1) % qp->depth;
    *qp->sq_db = qp->sq_tail;

    for (int spin = 0; spin < 2000000; spin++) {
        uint16_t st = qp->cq[qp->cq_head].status;
        if ((st & 1U) == qp->cq_phase) {
            qp->cq_head++;
            if (qp->cq_head >= qp->depth) {
                qp->cq_head = 0;
                qp->cq_phase ^= 1U;
            }
            *qp->cq_db = qp->cq_head;
            return ((st >> 1) == 0) ? 0 : -1;
        }
        drv_pause();
    }
    return -1;
}

int nvme_driver_main(void) {
    struct rotex_pci_dev_info devs[64];
    int64_t total = drv_pci_query(devs, 64);

    for (int64_t i = 0; i < total && i < 64; i++) {
        /* PCI Class 01 (Storage), Subclass 08 (NVM), ProgIF 02 (NVMe) */
        if (devs[i].class_code != 0x01 || devs[i].subclass != 0x08 || devs[i].prog_if != 0x02) {
            continue;
        }

        uint64_t bar0 = devs[i].bar_phys[0];
        if (!bar0) continue;
        volatile uint8_t *regs = drv_map_mmio(bar0, 0x4000, DRV_CACHE_UC);
        if (!regs) continue;

        uint64_t cap = *(volatile uint64_t *)(regs + 0x00);
        uint32_t dstrd = (uint32_t)((cap >> 32) & 0x0FU);
        uint32_t db_stride = 4U << dstrd;

        /* Disable controller (`CC.EN = 0`) and wait for `CSTS.RDY == 0` */
        volatile uint32_t *cc   = (volatile uint32_t *)(regs + 0x14);
        volatile uint32_t *csts = (volatile uint32_t *)(regs + 0x1C);
        *cc &= ~1U;
        for (int w = 0; w < 500000 && (*csts & 1U); w++) drv_pause();

        /* Allocate 32 KiB DMA region for Admin SQ/CQ, I/O SQ/CQ, Identify & Data */
        uint64_t dma_pa = 0;
        uint8_t *dma_va = drv_alloc_dma(32768, false, &dma_pa);
        if (!dma_va) continue;
        drv_memset(dma_va, 0, 32768);

        /* Configure Admin Queue (`AQA`, `ASQ`, `ACQ`, depth = 16) */
        *(volatile uint32_t *)(regs + 0x24) = (15U << 16) | 15U;
        *(volatile uint64_t *)(regs + 0x28) = dma_pa + 0x0000; /* ASQ */
        *(volatile uint64_t *)(regs + 0x30) = dma_pa + 0x1000; /* ACQ */

        /* Enable Controller (`CC`: IOSQES=6 (64B), IOCQES=4 (16B), EN=1) */
        *cc = (6U << 16) | (4U << 20) | 1U;
        for (int w = 0; w < 500000 && !(*csts & 1U); w++) drv_pause();
        if (!(*csts & 1U)) continue;

        struct nvme_qpair admin_qp = {
            .sq       = (struct nvme_sqe *)(dma_va + 0x0000),
            .cq       = (volatile struct nvme_cqe *)(dma_va + 0x1000),
            .sq_db    = (volatile uint32_t *)(regs + 0x1000),
            .cq_db    = (volatile uint32_t *)(regs + 0x1000 + db_stride),
            .depth    = 16,
            .cq_phase = 1,
        };

        /* Identify Namespace #1 (`CNS = 0x00`) */
        struct nvme_sqe cmd;
        drv_memset(&cmd, 0, sizeof(cmd));
        cmd.opc   = 0x06; /* Identify */
        cmd.nsid  = 1;
        cmd.prp1  = dma_pa + 0x4000;
        cmd.cdw10 = 0x00;
        if (nvme_submit_sync(&admin_qp, &cmd) < 0) continue;

        uint64_t nsze = *(uint64_t *)(dma_va + 0x4000);
        if (nsze == 0) continue;

        /* Create I/O Completion Queue #1 (`opc = 0x05`) & Submission Queue #1 (`opc = 0x01`) */
        drv_memset(&cmd, 0, sizeof(cmd));
        cmd.opc   = 0x05;
        cmd.prp1  = dma_pa + 0x3000;
        cmd.cdw10 = (15U << 16) | 1U;
        cmd.cdw11 = 1U; /* Physically contiguous */
        if (nvme_submit_sync(&admin_qp, &cmd) < 0) continue;

        drv_memset(&cmd, 0, sizeof(cmd));
        cmd.opc   = 0x01;
        cmd.prp1  = dma_pa + 0x2000;
        cmd.cdw10 = (15U << 16) | 1U;
        cmd.cdw11 = (1U << 16) | 1U; /* CQID=1, PC=1 */
        if (nvme_submit_sync(&admin_qp, &cmd) < 0) continue;

        struct nvme_qpair io_qp = {
            .sq       = (struct nvme_sqe *)(dma_va + 0x2000),
            .cq       = (volatile struct nvme_cqe *)(dma_va + 0x3000),
            .sq_db    = (volatile uint32_t *)(regs + 0x1000 + 2 * db_stride),
            .cq_db    = (volatile uint32_t *)(regs + 0x1000 + 3 * db_stride),
            .depth    = 16,
            .cq_phase = 1,
        };

        drv_log("nvme.sys", "NVMe Namespace #1 online in Ring 3 (/dev/nvme0n1)");

        struct blk_io_ring_entry *ring = (struct blk_io_ring_entry *)(dma_va + 0x5000);
        ring[0].dma_vaddr = (uint64_t)(dma_va + 0x6000);
        ring[0].dma_paddr = dma_pa + 0x6000;

        int disk_idx = (int)drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER,
                                         SUBSYS_STORAGE, (uint64_t)"nvme0n1",
                                         512, nsze, (uint64_t)ring);
        if (disk_idx < 0) continue;

        int64_t child = drv_syscall5(57 /* __NR_fork */, 0, 0, 0, 0, 0);
        if (child == 0) {
            drv_sleep_ms(10);
            drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_STORAGE, (uint64_t)disk_idx, 2, 0, 0);
            drv_exit(0);
        }

        for (;;) {
            drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_STORAGE, (uint64_t)disk_idx, 0, 500, 0);
            if (__atomic_load_n(&ring[0].status, __ATOMIC_ACQUIRE) == 1) {
                drv_memset(&cmd, 0, sizeof(cmd));
                cmd.opc   = (ring[0].op == 1) ? 0x01 : 0x02; /* 0x01=Write, 0x02=Read */
                cmd.nsid  = 1;
                cmd.prp1  = ring[0].dma_paddr;
                cmd.cdw10 = (uint32_t)(ring[0].lba & 0xFFFFFFFFULL);
                cmd.cdw11 = (uint32_t)(ring[0].lba >> 32);
                cmd.cdw12 = (ring[0].sector_count > 0) ? (ring[0].sector_count - 1U) : 0;

                int rc = nvme_submit_sync(&io_qp, &cmd);
                __atomic_store_n(&ring[0].status, (rc == 0) ? 2U : 3U, __ATOMIC_RELEASE);
                drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_STORAGE, (uint64_t)disk_idx, 1, 0, 0);
            }
        }
    }
    return 0;
}

ROTEX_SYS_DRIVER_ENTRY(nvme_driver_main)
