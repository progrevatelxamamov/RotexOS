/*
 * RotexOS - libpayload Kconfig configuration for Ring-3 USB Core (`xhci.sys`)
 *
 * Uses coreboot's battle-tested `libpayload` USB stack:
 *   - xHCI (USB 3.x), EHCI (USB 2.0), OHCI & UHCI (USB 1.1)
 *   - USB Hub (Root Hub + External Multi-TT/USB3 Hubs)
 *   - USB HID (Boot Keyboard + Mouse)
 *   - USB MSC (Bulk-Only Mass Storage Flash Drives / External SSDs)
 */

#ifndef _LIBPAYLOAD_CONFIG_H
#define _LIBPAYLOAD_CONFIG_H

#define CONFIG_LP_ARCH_X86                      1
#define CONFIG_LP_ARCH_X86_64                   1
#define CONFIG_LP_LITTLE_ENDIAN                 1
#define CONFIG_LP_IO_ADDRESS_SPACE              1
#define CONFIG_LP_USB                           1
#define CONFIG_LP_USB_PCI                       1
#define CONFIG_LP_USB_XHCI                      1
#define CONFIG_LP_USB_EHCI                      1
#define CONFIG_LP_USB_OHCI                      1
#define CONFIG_LP_USB_UHCI                      1
#define CONFIG_LP_USB_HUB                       1
#define CONFIG_LP_USB_HID                       1
#define CONFIG_LP_USB_MSC                       1
#define CONFIG_LP_USB_GEN_HUB                   1
#define CONFIG_LP_PC_KEYBOARD_LAYOUT_US         1

/* Pull in `CONFIG(...)` macro before `<libpayload.h>` uses `#if CONFIG(LP_GPL)` */
#include <kconfig.h>

#endif /* _LIBPAYLOAD_CONFIG_H */
