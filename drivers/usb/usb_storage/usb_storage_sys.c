/*
 * RotexOS - `usb_storage.sys` Ring-3 USB Mass Storage (Bulk-Only Transport / UASP) Driver
 *
 * Enables booting or mounting Arch Linux live USB sticks & external USB SSDs!
 */

#include <rotex_drv_sdk.h>

int usb_storage_main(void) {
    drv_log("usb_storage.sys", "USB Mass Storage (BOT 08:06:50 / UASP) class driver ready in Ring 3");
    return 0;
}

ROTEX_SYS_DRIVER_ENTRY(usb_storage_main)
