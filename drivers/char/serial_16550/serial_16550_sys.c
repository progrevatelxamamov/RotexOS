/*
 * RotexOS - `serial_16550.sys` Ring-3 16550A UART Serial Driver (`/dev/ttyS0`)
 *
 * Uses coreboot/libpayload 8250 presence check (`LSR != 0xFF` + Scratchpad R/W)
 * so modern laptops/PCs without a physical COM1 port exit cleanly instead of
 * reading floating `0xFF` bus bytes!
 */

#include <rotex_drv_sdk.h>

#define COM1_PORT 0x3F8

int serial_16550_main(void) {
    /* Hardware presence check (coreboot 8250 style + UART Scratchpad register 7) */
    uint8_t lsr = drv_inb(COM1_PORT + 5);
    uint8_t msr = drv_inb(COM1_PORT + 6);
    if (lsr == 0xFF && msr == 0xFF) {
        return 0; /* No physical 16550A UART on this PC */
    }
    drv_outb(COM1_PORT + 7, 0x5A);
    if (drv_inb(COM1_PORT + 7) != 0x5A) {
        return 0;
    }
    drv_outb(COM1_PORT + 7, 0xA5);
    if (drv_inb(COM1_PORT + 7) != 0xA5) {
        return 0;
    }

    /* Enable RX Data Available Interrupt (`IER = 0x01`) */
    drv_outb(COM1_PORT + 1, 0x01);
    int irq_slot = drv_irq_subscribe_isa(4);
    drv_log("serial_16550.sys", "16550A UART COM1 RX interrupt listener active in Ring 3");

    for (;;) {
        drv_irq_wait(irq_slot, 50);
        for (int guard = 0; guard < 64; guard++) {
            uint8_t st = drv_inb(COM1_PORT + 5);
            if (st == 0xFF || !(st & 0x01U)) break;
            uint8_t ch = drv_inb(COM1_PORT + 0);
            if (ch == 0x00 || ch == 0xFF) continue;
            if (ch == '\r') ch = '\n';
            drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_INPUT, 1, ch, 0, 0);
        }
    }
}

ROTEX_SYS_DRIVER_ENTRY(serial_16550_main)
