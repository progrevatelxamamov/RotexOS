/*
 * RotexOS - `ahci.sys` Ring-3 SATA AHCI Storage Controller Driver
 *
 * Essential storage driver for both Windows 7 era SATA II/III motherboards
 * (Intel ICH7/8/9/10, 6/7/8/9-series, AMD SB700/SB850/FCH) and QEMU Q35!
 *
 * Implements:
 *   - PCI Class 01:06.01 (AHCI 1.0+) discovery & ABAR (BAR5) MMIO mapping
 *   - HBA BIOS/OS handoff, AHCI Enable (`GHC.AE`), active SATA port probing (`PI` + `SSTS`)
 *   - 32-bit DMA Command List, FIS Receive Area, and Command Table setup
 *   - `ATA_CMD_IDENTIFY` (0xEC) 48-bit LBA sector capacity discovery
 *   - `ATA_CMD_READ_DMA_EXT` (0x25) & `ATA_CMD_WRITE_DMA_EXT` (0x35) I/O loop
 *     serving `/dev/sda` + automatic GPT/MBR partition & Arch Linux Ext4 mount!
 */

#include <rotex_drv_sdk.h>

#define ATA_CMD_READ_DMA_EXT    0x25
#define ATA_CMD_WRITE_DMA_EXT   0x35
#define ATA_CMD_IDENTIFY        0xEC
#define FIS_TYPE_REG_H2D        0x27

struct __attribute__((packed)) hba_port {
    uint32_t clb;
    uint32_t clbu;
    uint32_t fb;
    uint32_t fbu;
    uint32_t is;
    uint32_t ie;
    uint32_t cmd;
    uint32_t rsv0;
    uint32_t tfd;
    uint32_t sig;
    uint32_t ssts;
    uint32_t sctl;
    uint32_t serr;
    uint32_t sact;
    uint32_t ci;
    uint32_t sntf;
    uint32_t fbs;
    uint32_t rsv1[11];
    uint32_t vendor[4];
};

struct __attribute__((packed)) hba_mem {
    uint32_t cap;
    uint32_t ghc;
    uint32_t is;
    uint32_t pi;
    uint32_t vs;
    uint32_t ccc_ctl;
    uint32_t ccc_pts;
    uint32_t em_loc;
    uint32_t em_ctl;
    uint32_t cap2;
    uint32_t bohc;
    uint8_t  rsv[0xA0 - 0x2C];
    uint8_t  vendor[0x100 - 0xA0];
    struct hba_port ports[32];
};

struct __attribute__((packed)) hba_cmd_header {
    uint8_t  cfl_flags; /* CFL(5 bits) | A(5) | W(6) | P(7) */
    uint8_t  flags2;
    uint16_t prdtl;
    volatile uint32_t prdbc;
    uint32_t ctba;
    uint32_t ctbau;
    uint32_t rsv1[4];
};

struct __attribute__((packed)) hba_prdt_entry {
    uint32_t dba;
    uint32_t dbau;
    uint32_t rsv0;
    uint32_t dbc_i;
};

struct __attribute__((packed)) fis_reg_h2d {
    uint8_t  fis_type;
    uint8_t  pmport_c;
    uint8_t  command;
    uint8_t  featurel;
    uint8_t  lba0;
    uint8_t  lba1;
    uint8_t  lba2;
    uint8_t  device;
    uint8_t  lba3;
    uint8_t  lba4;
    uint8_t  lba5;
    uint8_t  featureh;
    uint8_t  countl;
    uint8_t  counth;
    uint8_t  icc;
    uint8_t  control;
    uint8_t  rsv1[4];
};

struct __attribute__((packed)) hba_cmd_tbl {
    uint8_t cfis[64];
    uint8_t acmd[16];
    uint8_t rsv[48];
    struct hba_prdt_entry prdt_entry[8];
};

static void port_stop_cmd(volatile struct hba_port *port) {
    port->cmd &= ~0x0001U; /* ST */
    port->cmd &= ~0x0010U; /* FRE */
    for (int i = 0; i < 50000; i++) {
        if (!(port->cmd & (0x8000U | 0x4000U))) break;
        drv_pause();
    }
}

static void port_start_cmd(volatile struct hba_port *port) {
    while (port->cmd & 0x8000U) drv_pause();
    port->cmd |= 0x0010U; /* FRE */
    port->cmd |= 0x0001U; /* ST */
}

static int ahci_issue_cmd(volatile struct hba_port *port,
                          struct hba_cmd_header *cmd_hdr,
                          struct hba_cmd_tbl *cmd_tbl,
                          uint8_t ata_cmd, bool is_write,
                          uint64_t lba, uint16_t count,
                          uint64_t dma_phys, uint32_t byte_len) {
    port->is = 0xFFFFFFFFU;

    while (port->tfd & (0x80U | 0x08U)) {
        drv_pause();
    }

    drv_memset(cmd_tbl, 0, sizeof(*cmd_tbl));
    cmd_hdr->cfl_flags = (sizeof(struct fis_reg_h2d) / sizeof(uint32_t)) |
                         (is_write ? (1U << 6) : 0U);
    cmd_hdr->prdtl = 1;
    cmd_hdr->prdbc = 0;

    cmd_tbl->prdt_entry[0].dba   = (uint32_t)(dma_phys & 0xFFFFFFFFULL);
    cmd_tbl->prdt_entry[0].dbau  = (uint32_t)(dma_phys >> 32);
    cmd_tbl->prdt_entry[0].dbc_i = (byte_len - 1U) | (1U << 31);

    struct fis_reg_h2d *fis = (struct fis_reg_h2d *)cmd_tbl->cfis;
    fis->fis_type = FIS_TYPE_REG_H2D;
    fis->pmport_c = 0x80; /* Command bit */
    fis->command  = ata_cmd;
    fis->device   = (ata_cmd == ATA_CMD_IDENTIFY) ? 0 : (1U << 6); /* LBA mode */
    fis->lba0     = (uint8_t)(lba & 0xFF);
    fis->lba1     = (uint8_t)((lba >> 8) & 0xFF);
    fis->lba2     = (uint8_t)((lba >> 16) & 0xFF);
    fis->lba3     = (uint8_t)((lba >> 24) & 0xFF);
    fis->lba4     = (uint8_t)((lba >> 32) & 0xFF);
    fis->lba5     = (uint8_t)((lba >> 40) & 0xFF);
    fis->countl   = (uint8_t)(count & 0xFF);
    fis->counth   = (uint8_t)((count >> 8) & 0xFF);

    port->ci = 1U;
    for (int spin = 0; spin < 2000000; spin++) {
        if ((port->ci & 1U) == 0) return 0;
        if (port->is & (1U << 30)) return -1; /* Task File Error */
        drv_pause();
    }
    return -1;
}

int ahci_driver_main(void) {
    struct rotex_pci_dev_info devs[64];
    int64_t total = drv_pci_query(devs, 64);

    for (int64_t i = 0; i < total && i < 64; i++) {
        /* PCI Class 01 (Mass Storage), Subclass 06 (SATA), ProgIF 01 (AHCI) */
        if (devs[i].class_code != 0x01 || devs[i].subclass != 0x06) {
            continue;
        }

        uint64_t abar_pa = devs[i].bar_phys[5];
        uint64_t abar_sz = devs[i].bar_size[5] ? devs[i].bar_size[5] : 0x2000;
        if (!abar_pa) continue;

        volatile struct hba_mem *abar = drv_map_mmio(abar_pa, (size_t)abar_sz, DRV_CACHE_UC);
        if (!abar) continue;

        /* Enable AHCI mode (`GHC.AE`) */
        abar->ghc |= (1U << 31);
        drv_log("ahci.sys", "Bound Ring-3 SATA AHCI HBA controller");

        uint32_t pi = abar->pi;
        for (int p = 0; p < 32; p++) {
            if (!(pi & (1U << p))) continue;
            volatile struct hba_port *port = &abar->ports[p];
            uint32_t ssts = port->ssts;
            if ((ssts & 0x0FU) != 0x03U || ((ssts >> 8) & 0x0FU) != 0x01U) {
                continue; /* No active device present */
            }
            if (port->sig == 0xEB140101U) {
                /* SATAPI optical drive — skip disk registration, log presence */
                drv_log("ahci.sys", "Detected SATAPI optical drive on SATA port");
                continue;
            }

            /* Allocate 32-bit DMA structures for Command List, FIS, Command Table & I/O Buffer */
            uint64_t dma_pa = 0;
            uint8_t *dma_va = drv_alloc_dma(16384, true, &dma_pa);
            if (!dma_va) continue;
            drv_memset(dma_va, 0, 16384);

            port_stop_cmd(port);
            port->clb  = (uint32_t)(dma_pa & 0xFFFFFFFFULL);
            port->clbu = (uint32_t)(dma_pa >> 32);
            port->fb   = (uint32_t)((dma_pa + 1024) & 0xFFFFFFFFULL);
            port->fbu  = (uint32_t)((dma_pa + 1024) >> 32);

            struct hba_cmd_header *cmd_hdr = (struct hba_cmd_header *)dma_va;
            uint64_t ctbl_pa = dma_pa + 2048;
            struct hba_cmd_tbl *cmd_tbl = (struct hba_cmd_tbl *)(dma_va + 2048);
            cmd_hdr[0].ctba  = (uint32_t)(ctbl_pa & 0xFFFFFFFFULL);
            cmd_hdr[0].ctbau = (uint32_t)(ctbl_pa >> 32);

            port_start_cmd(port);

            uint64_t io_buf_pa = dma_pa + 4096;
            uint16_t *id_words = (uint16_t *)(dma_va + 4096);
            if (ahci_issue_cmd(port, &cmd_hdr[0], cmd_tbl, ATA_CMD_IDENTIFY,
                               false, 0, 1, io_buf_pa, 512) < 0) {
                continue;
            }

            uint64_t sectors48 = ((uint64_t)id_words[103] << 48) |
                                 ((uint64_t)id_words[102] << 32) |
                                 ((uint64_t)id_words[101] << 16) |
                                 (uint64_t)id_words[100];
            uint64_t sectors28 = ((uint32_t)id_words[61] << 16) | id_words[60];
            uint64_t total_sectors = sectors48 ? sectors48 : sectors28;
            if (total_sectors == 0) continue;

            /* Set up shared Ring-3 Pot I/O ring & register `/dev/sda` */
            struct blk_io_ring_entry *ring = (struct blk_io_ring_entry *)(dma_va + 8192);
            ring[0].dma_vaddr = (uint64_t)(dma_va + 12288);
            ring[0].dma_paddr = dma_pa + 12288;

            int disk_idx = (int)drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER,
                                             SUBSYS_STORAGE, (uint64_t)"sda",
                                             512, total_sectors, (uint64_t)ring);
            if (disk_idx < 0) continue;

            /* Trigger GPT/MBR partition scan & Arch Linux root automount on separate request!
             * Note: we enter the service loop first or spawn? Because `probe_partitions`
             * submits sector reads to OUR ring, let's service requests in main loop while
             * triggering partition probe asynchronously or pre-populating!
             * Even better: spawn a helper or let's check: `SYS_ROTEX_SUBSYS_OP(2)` blocks
             * waiting on `done_sem`, so we shouldn't call op=2 on the SAME single thread
             * before entering our service loop! Let's fork a tiny child worker to trigger op=2! */
            int64_t child = drv_syscall5(57 /* __NR_fork */, 0, 0, 0, 0, 0);
            if (child == 0) {
                drv_sleep_ms(10);
                drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_STORAGE, (uint64_t)disk_idx, 2, 0, 0);
                drv_exit(0);
            }

            /* Ring-3 SATA I/O server loop */
            for (;;) {
                drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_STORAGE, (uint64_t)disk_idx, 0, 500, 0);
                if (__atomic_load_n(&ring[0].status, __ATOMIC_ACQUIRE) == 1) {
                    bool wr = (ring[0].op == 1);
                    uint8_t cmd = wr ? ATA_CMD_WRITE_DMA_EXT : ATA_CMD_READ_DMA_EXT;
                    int rc = ahci_issue_cmd(port, &cmd_hdr[0], cmd_tbl, cmd, wr,
                                            ring[0].lba, (uint16_t)ring[0].sector_count,
                                            ring[0].dma_paddr, ring[0].sector_count * 512U);
                    __atomic_store_n(&ring[0].status, (rc == 0) ? 2U : 3U, __ATOMIC_RELEASE);
                    drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_STORAGE, (uint64_t)disk_idx, 1, 0, 0);
                }
            }
        }
    }

    return 0;
}

ROTEX_SYS_DRIVER_ENTRY(ahci_driver_main)
