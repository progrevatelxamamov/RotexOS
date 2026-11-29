/*
 * RotexOS - `uhci_ohci.sys` Ring-3 USB 1.1 Companion Host Controller Driver
 *
 * Supports UHCI (`0C:03.00`, Intel ICH7/8/9/10) and OHCI (`0C:03.10`, AMD/ATI SB700/SB850)
 * companion controllers used on Windows 7 era motherboards for Low-Speed/Full-Speed
 * USB keyboards and mice when not routed through an EHCI rate-matching hub.
 */

#include <rotex_drv_sdk.h>

int uhci_ohci_main(void) {
    struct rotex_pci_dev_info devs[64];
    int64_t total = drv_pci_query(devs, 64);

    for (int64_t i = 0; i < total && i < 64; i++) {
        if (devs[i].class_code != 0x0C || devs[i].subclass != 0x03) continue;

        uint16_t bdf = ((uint16_t)devs[i].bus << 8) | ((uint16_t)devs[i].slot << 3) | devs[i].func;
        if (devs[i].prog_if == 0x00 && (devs[i].bar_flags[4] & 1U)) {
            /* UHCI I/O-port controller (BAR4) */
            uint16_t io = (uint16_t)devs[i].bar_phys[4];
            drv_outw(io + 0x00, 0x0004U); /* GRESET */
            drv_sleep_ms(10);
            drv_outw(io + 0x00, 0x0000U);
            drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_USB, (uint64_t)"uhci-hcd", bdf, 0, 0);
            drv_log("uhci_ohci.sys", "Bound USB 1.1 UHCI Companion Controller in Ring 3");
        } else if (devs[i].prog_if == 0x10 && devs[i].bar_phys[0]) {
            /* OHCI MMIO controller (BAR0) */
            volatile uint32_t *mmio = drv_map_mmio(devs[i].bar_phys[0], 0x1000, DRV_CACHE_UC);
            if (mmio) {
                mmio[0x08 / 4] = 1U; /* HcCommandStatus.HCR = 1 */
                drv_sleep_ms(2);
                drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_USB, (uint64_t)"ohci-pci", bdf, 0, 0);
                drv_log("uhci_ohci.sys", "Bound USB 1.1 OHCI Companion Controller in Ring 3");
            }
        }
    }
    return 0;
}

ROTEX_SYS_DRIVER_ENTRY(uhci_ohci_main)
