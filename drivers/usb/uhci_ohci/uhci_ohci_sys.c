/*
 * RotexOS - `uhci_ohci.sys` Ring-3 USB 1.1 Companion Module
 *
 * Full UHCI (`uhci.c`) and OHCI (`ohci.c`) USB 1.1 controller scheduling are
 * actively driven by coreboot `libpayload` inside the unified Ring-3 USB Core
 * (`xhci.sys`) so companion controllers never race over PCI I/O or MMIO BARs!
 */

#include <rotex_drv_sdk.h>

int uhci_ohci_main(void) {
    return 0;
}

ROTEX_SYS_DRIVER_ENTRY(uhci_ohci_main)
