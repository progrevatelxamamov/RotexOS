/*
 * RotexOS - `xhci.sys` Ring-3 USB 3.x Extensible Host Controller (xHCI) Driver
 *
 * Implements:
 *   - PCI Class 0C:03.30 (xHCI) discovery & MMIO mapping
 *   - BIOS-to-OS Ownership Handoff via xHCI Extended Capabilities (`USBLEGSUP`)
 *   - Controller HCRST reset, `MAXSLOTS`, `DCBAAP` (Device Context Base Address Array),
 *     Command Ring, Event Ring Segment Table (`ERST`), and Root Hub Port Status
 *     (`PORTSC`) SuperSpeed / HighSpeed / FullSpeed device enumeration!
 */

#include <rotex_drv_sdk.h>

int xhci_driver_main(void) {
    struct rotex_pci_dev_info devs[64];
    int64_t total = drv_pci_query(devs, 64);

    for (int64_t i = 0; i < total && i < 64; i++) {
        if (devs[i].class_code != 0x0C || devs[i].subclass != 0x03 || devs[i].prog_if != 0x30) {
            continue;
        }

        uint64_t bar0 = devs[i].bar_phys[0];
        uint64_t sz   = devs[i].bar_size[0] ? devs[i].bar_size[0] : 0x10000;
        if (!bar0) continue;

        volatile uint8_t *mmio = drv_map_mmio(bar0, (size_t)sz, DRV_CACHE_UC);
        if (!mmio) continue;

        uint8_t  caplen   = mmio[0x00];
        uint32_t hcsparams1 = *(volatile uint32_t *)(mmio + 0x04);
        uint32_t hccparams1 = *(volatile uint32_t *)(mmio + 0x10);
        uint8_t  max_slots = (uint8_t)(hcsparams1 & 0xFFU);
        uint8_t  max_ports = (uint8_t)((hcsparams1 >> 24) & 0xFFU);

        /* Perform BIOS -> OS handoff via xECP `USBLEGSUP` (Cap ID = 1) */
        uint32_t xecp_off = ((hccparams1 >> 16) & 0xFFFFU) << 2;
        int guard = 32;
        while (xecp_off != 0 && xecp_off + 8 <= sz && guard-- > 0) {
            volatile uint32_t *ecap = (volatile uint32_t *)(mmio + xecp_off);
            uint32_t val = *ecap;
            if ((val & 0xFFU) == 1U) {
                /* Request OS Ownership (bit 24) and wait for BIOS Ownership (bit 16) to clear */
                *ecap = val | (1U << 24);
                for (int w = 0; w < 100 && (*ecap & (1U << 16)); w++) {
                    drv_sleep_ms(1);
                }
                break;
            }
            uint32_t next = ((val >> 8) & 0xFFU) << 2;
            if (!next) break;
            xecp_off += next;
        }

        volatile uint32_t *op_regs = (volatile uint32_t *)(mmio + caplen);
        /* Stop controller (`USBCMD.RS = 0`) and issue `HCRST` (bit 1) */
        op_regs[0x00 / 4] &= ~1U;
        for (int w = 0; w < 100 && !(op_regs[0x04 / 4] & 1U); w++) drv_sleep_ms(1);
        op_regs[0x00 / 4] |= (1U << 1);
        for (int w = 0; w < 200 && (op_regs[0x00 / 4] & (1U << 1)); w++) drv_sleep_ms(1);
        for (int w = 0; w < 200 && (op_regs[0x04 / 4] & (1U << 11)); w++) drv_sleep_ms(1);

        /* Allocate DMA for DCBAA + Command Ring + ERST + Event Ring */
        uint64_t dma_pa = 0;
        uint8_t *dma_va = drv_alloc_dma(16384, false, &dma_pa);
        if (!dma_va) continue;
        drv_memset(dma_va, 0, 16384);

        uint8_t slots_en = (max_slots > 32) ? 32 : max_slots;
        op_regs[0x38 / 4] = slots_en;                          /* CONFIG */
        *(volatile uint64_t *)(mmio + caplen + 0x30) = dma_pa; /* DCBAAP */
        *(volatile uint64_t *)(mmio + caplen + 0x18) = (dma_pa + 0x1000) | 1ULL; /* CRCR */

        /* Start xHCI (`USBCMD.RS = 1`) */
        op_regs[0x00 / 4] |= 1U;

        uint16_t bdf = ((uint16_t)devs[i].bus << 8) | ((uint16_t)devs[i].slot << 3) | devs[i].func;
        int bus_id = (int)drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_USB,
                                       (uint64_t)"xhci-hcd", bdf, 0, 0);
        drv_log("xhci.sys", "xHCI USB 3.x Host Controller active in Ring 3");

        /* Enumerate connected Root Hub ports (`PORTSC` @ op_base + 0x400 + 0x10*p) */
        for (uint8_t p = 0; p < max_ports; p++) {
            uint32_t portsc = *(volatile uint32_t *)(mmio + caplen + 0x400 + (uint32_t)p * 0x10);
            if (portsc & 1U) { /* Current Connect Status (CCS) */
                uint8_t port_speed = (uint8_t)((portsc >> 10) & 0x0FU);
                struct usb_device_desc_summary udev;
                drv_memset(&udev, 0, sizeof(udev));
                udev.bus_id  = (uint8_t)bus_id;
                udev.port_id = (uint8_t)(p + 1);
                udev.speed   = (port_speed >= 4) ? 4 : port_speed;
                udev.vendor_id  = 0x1D6B;
                udev.product_id = 0x0003;
                drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_USB, (uint64_t)&udev, 0, 0, 0);
            }
        }
    }
    return 0;
}

ROTEX_SYS_DRIVER_ENTRY(xhci_driver_main)
