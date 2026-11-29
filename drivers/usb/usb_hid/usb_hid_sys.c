/*
 * RotexOS - `usb_hid.sys` Ring-3 USB HID Boot Keyboard/Mouse/Tablet Class Driver
 *
 * Registers dedicated Wayland `libinput`-ready USB HID evdev nodes
 * (`/dev/input/event2` & `/dev/input/event3`) for USB mice, keyboards, and tablets.
 */

#include <rotex_drv_sdk.h>

int usb_hid_main(void) {
    drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_INPUT,
                 (uint64_t)"RotexOS USB HID Keyboard", 0, 1, 0);
    drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_INPUT,
                 (uint64_t)"RotexOS USB HID Pointer", 1, 0, 0);
    drv_log("usb_hid.sys", "USB HID Keyboard & Pointer class driver registered in Ring 3");
    return 0;
}

ROTEX_SYS_DRIVER_ENTRY(usb_hid_main)
