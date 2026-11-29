/*
 * RotexOS - `ehci.sys` Ring-3 USB 2.0 Module
 *
 * Full EHCI USB 2.0 DMA, Periodic/Async Schedule, Root Hub, and EECP Handoff
 * are actively driven by coreboot `libpayload` (`ehci.c` + `ehci_rh.c`) inside
 * the unified Ring-3 USB Core (`xhci.sys`) so all USB 1.1/2.0/3.x buses share
 * a single coherent hub/HID/MSC device tree without register races!
 */

#include <rotex_drv_sdk.h>

int ehci_driver_main(void) {
    return 0;
}

ROTEX_SYS_DRIVER_ENTRY(ehci_driver_main)
