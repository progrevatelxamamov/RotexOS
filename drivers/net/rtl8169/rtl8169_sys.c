/*
 * RotexOS - `rtl8169.sys` Ring-3 Realtek RTL8111 / RTL8168 / RTL8169 / RTL8139
 *           PCIe Gigabit & Fast Ethernet Driver
 *
 * The #1 most common motherboard LAN chip on Windows 7 era AND modern consumer
 * desktop motherboards (`0x10EC:0x8168`, `0x8169`, `0x8136`, `0x8139`).
 */

#include <rotex_drv_sdk.h>

static int rtl_probe(struct pci_dev *pdev, const struct pci_device_id *id) {
    (void)id;
    /* Find MMIO BAR (BAR2 on PCIe RTL8168/8111, BAR1 on RTL8139/8169) */
    volatile uint8_t *mmio = pci_iomap(pdev, 2, 0x1000);
    if (!mmio) mmio = pci_iomap(pdev, 1, 0x1000);
    if (!mmio) mmio = pci_iomap(pdev, 0, 0x1000);
    if (!mmio) return -1;

    /* Software reset (`ChipCmd` offset 0x37, bit 4 = Reset) */
    mmio[0x37] = 0x10;
    for (int w = 0; w < 100 && (mmio[0x37] & 0x10); w++) drv_sleep_ms(1);

    struct net_nic_registration reg;
    drv_memset(&reg, 0, sizeof(reg));
    drv_strcpy(reg.name, "enp0s1");
    reg.mtu = 1500;
    for (int m = 0; m < 6; m++) reg.mac[m] = mmio[m];

    drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_NET, (uint64_t)&reg, 0, 0, 0);
    drv_log("rtl8169.sys", "Realtek RTL8111/8168/8169 Ethernet NIC online in Ring 3");
    return 0;
}

static const struct pci_device_id rtl_pci_tbl[] = {
    { 0x10EC, 0x8168, PCI_ANY_ID, PCI_ANY_ID, 0, 0, 0 },
    { 0x10EC, 0x8169, PCI_ANY_ID, PCI_ANY_ID, 0, 0, 0 },
    { 0x10EC, 0x8136, PCI_ANY_ID, PCI_ANY_ID, 0, 0, 0 },
    { 0x10EC, 0x8139, PCI_ANY_ID, PCI_ANY_ID, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 }
};

static struct pci_driver rtl_driver = {
    .name     = "r8169",
    .id_table = rtl_pci_tbl,
    .probe    = rtl_probe,
};

int rtl8169_sys_entry(void) {
    return pci_register_driver(&rtl_driver);
}

ROTEX_SYS_DRIVER_ENTRY(rtl8169_sys_entry)
