/*
 * RotexOS - `serial_16550.sys` Ring-3 16550A UART Serial Driver (`/dev/ttyS0`)
 *
 * Listens on ISA IRQ 4 (`COM1` `0x3F8`) so headless serial consoles (`-serial stdio`)
 * feed interactive keystrokes directly into the RotexOS / Arch Linux TTY!
 */

#include <rotex_drv_sdk.h>

#define COM1_PORT 0x3F8

int serial_16550_main(void) {
    /* Enable RX Data Available Interrupt (`IER = 0x01`) */
    drv_outb(COM1_PORT + 1, 0x01);
    int irq_slot = drv_irq_subscribe_isa(4);
    drv_log("serial_16550.sys", "16550A UART COM1 RX interrupt listener active in Ring 3");

    for (;;) {
        drv_irq_wait(irq_slot, 50);
        while (drv_inb(COM1_PORT + 5) & 0x01U) {
            uint8_t ch = drv_inb(COM1_PORT + 0);
            if (ch == '\r') ch = '\n';
            drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_INPUT, 1, ch, 0, 0);
        }
    }
}

ROTEX_SYS_DRIVER_ENTRY(serial_16550_main)
