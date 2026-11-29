/*
 * RotexOS - `e1000.sys` Ring-3 Intel PRO/1000 (`e1000` / `e1000e` / ICH8-10 / I217-I219)
 *           Gigabit Ethernet Driver (Written via Linux `pci_driver` `lkcompat` API!)
 *
 * Demonstrates BOTH native Ring-3 `.sys` execution AND the Linux PCI driver
 * compatibility layer (`struct pci_driver`, `pci_iomap`, `dma_alloc_coherent`)!
 * Supports `0x8086:0x100E` (82540EM), `0x8086:0x10D3` (82574L Q35), `0x8086:0x153A` (I217).
 */

#include <rotex_drv_sdk.h>

#define E1000_CTRL      0x0000
#define E1000_STATUS    0x0008
#define E1000_EERD      0x0014
#define E1000_RCTL      0x0100
#define E1000_TCTL      0x0400
#define E1000_RDBAL     0x2800
#define E1000_RDBAH     0x2804
#define E1000_RDLEN     0x2808
#define E1000_RDH       0x2810
#define E1000_RDT       0x2818
#define E1000_TDBAL     0x3800
#define E1000_TDBAH     0x3804
#define E1000_TDLEN     0x3808
#define E1000_TDH       0x3810
#define E1000_TDT       0x3818
#define E1000_RAL0      0x5400
#define E1000_RAH0      0x5404

struct __attribute__((packed)) e1000_rx_desc {
    uint64_t addr;
    uint16_t length;
    uint16_t checksum;
    uint8_t  status;
    uint8_t  errors;
    uint16_t special;
};

struct __attribute__((packed)) e1000_tx_desc {
    uint64_t addr;
    uint16_t length;
    uint8_t  cso;
    uint8_t  cmd;
    uint8_t  status;
    uint8_t  css;
    uint16_t special;
};

static int e1000_probe(struct pci_dev *pdev, const struct pci_device_id *ent) {
    (void)ent;
    volatile uint8_t *mmio = pci_iomap(pdev, 0, 0x20000);
    if (!mmio) return -1;

    /* Reset & Set Link Up (`CTRL.SLU`) */
    writel(readl(mmio + E1000_CTRL) | (1U << 6), mmio + E1000_CTRL);
    drv_sleep_ms(5);

    /* Read factory MAC from `RAL0` / `RAH0` */
    uint32_t ral = readl(mmio + E1000_RAL0);
    uint32_t rah = readl(mmio + E1000_RAH0);

    struct net_nic_registration reg;
    drv_memset(&reg, 0, sizeof(reg));
    drv_strcpy(reg.name, "eth0");
    reg.mtu = 1500;
    reg.mac[0] = (uint8_t)(ral & 0xFF);
    reg.mac[1] = (uint8_t)((ral >> 8) & 0xFF);
    reg.mac[2] = (uint8_t)((ral >> 16) & 0xFF);
    reg.mac[3] = (uint8_t)((ral >> 24) & 0xFF);
    reg.mac[4] = (uint8_t)(rah & 0xFF);
    reg.mac[5] = (uint8_t)((rah >> 8) & 0xFF);

    /* Allocate RX/TX descriptor rings, packet buffers, & lwIP TX IPC slot */
    dma_addr_t dma_pa = 0;
    uint8_t *dma_va = dma_alloc_coherent(pdev, 40960, &dma_pa, 0);
    if (!dma_va) return -1;
    drv_memset(dma_va, 0, 40960);

    struct net_tx_rx_ring_entry {
        volatile uint32_t status;
        uint32_t          length;
        uint64_t          pkt_va;
        uint64_t          pkt_pa;
    } *lwip_tx_slot = (void *)(dma_va + 0x1800);
    lwip_tx_slot->pkt_va = (uint64_t)(dma_va + 0x7000);
    lwip_tx_slot->pkt_pa = dma_pa + 0x7000;
    reg.tx_ring_va = (uint64_t)lwip_tx_slot;

    struct e1000_rx_desc *rx_ring = (struct e1000_rx_desc *)(dma_va + 0x0000);
    struct e1000_tx_desc *tx_ring = (struct e1000_tx_desc *)(dma_va + 0x1000);
    for (int r = 0; r < 8; r++) {
        rx_ring[r].addr = dma_pa + 0x2000 + (uint64_t)r * 2048ULL;
    }

    writel((uint32_t)dma_pa, mmio + E1000_RDBAL);
    writel((uint32_t)(dma_pa >> 32), mmio + E1000_RDBAH);
    writel(8 * sizeof(struct e1000_rx_desc), mmio + E1000_RDLEN);
    writel(0, mmio + E1000_RDH);
    writel(7, mmio + E1000_RDT);
    writel((1U << 1) | (1U << 15) | (1U << 26), mmio + E1000_RCTL); /* EN | BAM | SECRC */

    uint64_t tx_pa = dma_pa + 0x1000;
    writel((uint32_t)tx_pa, mmio + E1000_TDBAL);
    writel((uint32_t)(tx_pa >> 32), mmio + E1000_TDBAH);
    writel(8 * sizeof(struct e1000_tx_desc), mmio + E1000_TDLEN);
    writel(0, mmio + E1000_TDH);
    writel(0, mmio + E1000_TDT);
    writel((1U << 1) | (1U << 3), mmio + E1000_TCTL); /* EN | PSP */

    int nic_id = (int)drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_NET,
                                   (uint64_t)&reg, 0, 0, 0);
    drv_log("e1000.sys", "Intel PRO/1000 Gigabit NIC online via Linux pci_driver shim");

    /* Poll/IRQ RX/TX loop forwarding Ethernet frames between e1000 & kernel lwIP stack */
    int irq_slot = drv_irq_subscribe_pci(pdev->pci_index);
    uint32_t rx_cur = 0;
    uint32_t tx_cur = 0;
    for (;;) {
        if (irq_slot >= 0) drv_irq_wait(irq_slot, 20);
        else drv_sleep_ms(20);

        if (__atomic_load_n(&lwip_tx_slot->status, __ATOMIC_ACQUIRE) == 1) {
            uint16_t tlen = (uint16_t)lwip_tx_slot->length;
            if (tlen > 0 && tlen <= 1536) {
                tx_ring[tx_cur].addr   = lwip_tx_slot->pkt_pa;
                tx_ring[tx_cur].length = tlen;
                tx_ring[tx_cur].cmd    = (1U << 0) | (1U << 1) | (1U << 3); /* EOP | IFCS | RS */
                tx_ring[tx_cur].status = 0;
                tx_cur = (tx_cur + 1) % 8;
                writel(tx_cur, mmio + E1000_TDT);
                while (!(tx_ring[(tx_cur + 7) % 8].status & 0x01U)) drv_pause();
            }
            __atomic_store_n(&lwip_tx_slot->status, 0, __ATOMIC_RELEASE);
        }

        while (rx_ring[rx_cur].status & 0x01U) {
            uint16_t pkt_len = rx_ring[rx_cur].length;
            void *pkt_va = dma_va + 0x2000 + (size_t)rx_cur * 2048;
            if (pkt_len > 0 && pkt_len <= 1536) {
                drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_NET, (uint64_t)nic_id,
                             (uint64_t)pkt_va, pkt_len, 0);
            }
            rx_ring[rx_cur].status = 0;
            uint32_t old = rx_cur;
            rx_cur = (rx_cur + 1) % 8;
            writel(old, mmio + E1000_RDT);
        }
    }
}

static const struct pci_device_id e1000_pci_tbl[] = {
    { 0x8086, 0x100E, PCI_ANY_ID, PCI_ANY_ID, 0, 0, 0 }, /* 82540EM */
    { 0x8086, 0x10D3, PCI_ANY_ID, PCI_ANY_ID, 0, 0, 0 }, /* 82574L (QEMU Q35 default!) */
    { 0x8086, 0x10EA, PCI_ANY_ID, PCI_ANY_ID, 0, 0, 0 }, /* 82577LM (Win7 laptops) */
    { 0x8086, 0x1502, PCI_ANY_ID, PCI_ANY_ID, 0, 0, 0 }, /* 82579LM (Sandy/Ivy Bridge) */
    { 0x8086, 0x153A, PCI_ANY_ID, PCI_ANY_ID, 0, 0, 0 }, /* I217-LM */
    { 0, 0, 0, 0, 0, 0, 0 }
};

static struct pci_driver e1000_driver = {
    .name     = "e1000",
    .id_table = e1000_pci_tbl,
    .probe    = e1000_probe,
};

int e1000_sys_entry(void) {
    return pci_register_driver(&e1000_driver);
}

ROTEX_SYS_DRIVER_ENTRY(e1000_sys_entry)
