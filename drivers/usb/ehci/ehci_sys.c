/*
 * RotexOS - `ehci.sys` Ring-3 USB 2.0 Enhanced Host Controller (EHCI) Driver
 *
 * Vital for Windows 7 era PCs (Intel ICH7/8/9/10, 5/6/7-series, AMD SB700/SB850,
 * NVIDIA MCP) that rely on EHCI USB 2.0 controllers (PCI Class 0C:03.20) for
 * USB keyboards, mice, flash drives, and audio interfaces!
 */

#include <rotex_drv_sdk.h>

int ehci_driver_main(void) {
    struct rotex_pci_dev_info devs[64];
    int64_t total = drv_pci_query(devs, 64);

    for (int64_t i = 0; i < total && i < 64; i++) {
        if (devs[i].class_code != 0x0C || devs[i].subclass != 0x03 || devs[i].prog_if != 0x20) {
            continue;
        }

        uint64_t bar0 = devs[i].bar_phys[0];
        if (!bar0) continue;
        volatile uint8_t *mmio = drv_map_mmio(bar0, 0x1000, DRV_CACHE_UC);
        if (!mmio) continue;

        uint8_t  caplen    = mmio[0x00];
        uint32_t hcsparams = *(volatile uint32_t *)(mmio + 0x04);
        uint32_t hccparams = *(volatile uint32_t *)(mmio + 0x08);
        uint8_t  n_ports   = (uint8_t)(hcsparams & 0x0FU);

        /* EHCI BIOS -> OS Ownership Handoff via EECP in PCI Config Space */
        uint8_t eecp = (uint8_t)((hccparams >> 8) & 0xFFU);
        if (eecp >= 0x40) {
            uint32_t legsup = drv_pci_read((uint32_t)i, eecp, 4);
            if ((legsup & 0xFFU) == 0x01U) {
                drv_pci_write((uint32_t)i, eecp, 4, legsup | (1U << 24));
                for (int w = 0; w < 100; w++) {
                    if (!(drv_pci_read((uint32_t)i, eecp, 4) & (1U << 16))) break;
                    drv_sleep_ms(1);
                }
            }
        }

        volatile uint32_t *op = (volatile uint32_t *)(mmio + caplen);
        /* Halt & Reset EHCI controller (`USBCMD.RS=0`, then `HCRESET`) */
        op[0x00 / 4] &= ~1U;
        for (int w = 0; w < 50 && !(op[0x04 / 4] & (1U << 12)); w++) drv_sleep_ms(1);
        op[0x00 / 4] |= (1U << 1);
        for (int w = 0; w < 100 && (op[0x00 / 4] & (1U << 1)); w++) drv_sleep_ms(1);

        /* Allocate 32-bit Periodic Frame List & Async QH DMA (< 4 GiB required by EHCI) */
        uint64_t dma_pa = 0;
        uint32_t *dma_va = drv_alloc_dma(8192, true, &dma_pa);
        if (!dma_va) continue;
        for (int f = 0; f < 1024; f++) dma_va[f] = 1U; /* T-bit = 1 (empty schedule) */

        op[0x10 / 4] = 0;                       /* CTRLDSSEGMENT = low 4 GiB */
        op[0x14 / 4] = (uint32_t)dma_pa;        /* PERIODICLISTBASE */
        op[0x00 / 4] = (8U << 16) | 1U;         /* ITC=8 microframes, Run=1 */
        op[0x40 / 4] = 1U;                      /* CONFIGFLAG = route all ports to EHCI */
        drv_sleep_ms(10);

        uint16_t bdf = ((uint16_t)devs[i].bus << 8) | ((uint16_t)devs[i].slot << 3) | devs[i].func;
        int bus_id = (int)drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_USB,
                                       (uint64_t)"ehci-pci", bdf, 0, 0);
        drv_log("ehci.sys", "EHCI USB 2.0 Host Controller active in Ring 3 (Win7-era compatible)");

        for (uint8_t p = 0; p < n_ports; p++) {
            uint32_t portsc = op[(0x44 / 4) + p];
            if (portsc & 1U) {
                struct usb_device_desc_summary udev = {
                    .bus_id = (uint8_t)bus_id,
                    .port_id = (uint8_t)(p + 1),
                    .speed = 3, /* HighSpeed 480 Mbps */
                    .vendor_id = 0x1D6B,
                    .product_id = 0x0002,
                };
                drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_USB, (uint64_t)&udev, 0, 0, 0);
            }
        }
    }
    return 0;
}

ROTEX_SYS_DRIVER_ENTRY(ehci_driver_main)
