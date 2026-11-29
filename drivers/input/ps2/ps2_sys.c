/*
 * RotexOS - `ps2.sys` Ring-3 i8042 PS/2 Keyboard & Mouse Input Driver
 *
 * Subscribes to ISA IRQ 1 (Keyboard) and IRQ 12 (PS/2 Aux Mouse), translates
 * Set-1 scancodes into BOTH:
 *   1. Linux `evdev` events (`/dev/input/event0` & `/dev/input/event1`) for
 *      `libinput` / `KWin6` Wayland compositor input
 *   2. Interactive ASCII TTY console input (`/dev/console`, `/dev/tty1`)!
 */

#include <rotex_drv_sdk.h>

static const char g_scancode_ascii[128] = {
    0,  27, '1','2','3','4','5','6','7','8','9','0','-','=', '\b',
    '\t','q','w','e','r','t','y','u','i','o','p','[',']','\n', 0,
    'a','s','d','f','g','h','j','k','l',';','\'','`', 0, '\\',
    'z','x','c','v','b','n','m',',','.','/', 0, '*', 0, ' '
};

static const char g_scancode_shift[128] = {
    0,  27, '!','@','#','$','%','^','&','*','(',')','_','+', '\b',
    '\t','Q','W','E','R','T','Y','U','I','O','P','{','}','\n', 0,
    'A','S','D','F','G','H','J','K','L',':','"','~', 0, '|',
    'Z','X','C','V','B','N','M','<','>','?', 0, '*', 0, ' '
};

static void emit_evdev(int dev_id, uint16_t type, uint16_t code, int32_t value) {
    uint64_t packed = ((uint64_t)code << 32) | (uint32_t)value;
    drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_INPUT, 0, (uint64_t)dev_id, type, packed);
}

int ps2_driver_main(void) {
    int kbd_ev = (int)drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_INPUT,
                                   (uint64_t)"AT Translated Set 2 keyboard", 0, 1, 0);
    int mse_ev = (int)drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_INPUT,
                                   (uint64_t)"ImPS/2 Generic Wheel Mouse", 1, 0, 0);

    /* Flush i8042 output buffer */
    for (int i = 0; i < 32 && (drv_inb(0x64) & 0x01); i++) {
        (void)drv_inb(0x60);
    }

    /* Enable PS/2 Auxiliary mouse port & data reporting */
    drv_outb(0x64, 0xA8);
    drv_outb(0x64, 0xD4);
    drv_outb(0x60, 0xF4);
    (void)drv_inb(0x60);

    int irq_kbd = drv_irq_subscribe_isa(1);
    (void)drv_irq_subscribe_isa(12);

    drv_log("ps2.sys", "Ring-3 i8042 PS/2 Keyboard & Mouse driver active (evdev + tty)");

    bool shift = false;
    uint8_t mpkt[3];
    int midx = 0;

    for (;;) {
        drv_irq_wait(irq_kbd, 20);

        while (drv_inb(0x64) & 0x01) {
            uint8_t status = drv_inb(0x64);
            uint8_t data   = drv_inb(0x60);

            if (status & 0x20) {
                /* PS/2 Mouse byte */
                if (midx == 0 && !(data & 0x08)) continue;
                mpkt[midx++] = data;
                if (midx == 3) {
                    midx = 0;
                    int32_t dx = (int32_t)mpkt[1] - ((mpkt[0] & 0x10) ? 256 : 0);
                    int32_t dy = -((int32_t)mpkt[2] - ((mpkt[0] & 0x20) ? 256 : 0));
                    if (dx != 0) emit_evdev(mse_ev, EV_REL, REL_X, dx);
                    if (dy != 0) emit_evdev(mse_ev, EV_REL, REL_Y, dy);
                    emit_evdev(mse_ev, EV_KEY, BTN_LEFT,  (mpkt[0] & 0x01) ? 1 : 0);
                    emit_evdev(mse_ev, EV_KEY, BTN_RIGHT, (mpkt[0] & 0x02) ? 1 : 0);
                    emit_evdev(mse_ev, EV_SYN, SYN_REPORT, 0);
                }
            } else {
                /* PS/2 Keyboard Set-1 scancode (Linux KEY_* codes match Set-1 1..88!) */
                if (data == 0xE0) continue;
                bool released = (data & 0x80U) != 0;
                uint8_t code  = data & 0x7FU;

                if (code == 0x2A || code == 0x36) {
                    shift = !released;
                }

                emit_evdev(kbd_ev, EV_KEY, code, released ? 0 : 1);
                emit_evdev(kbd_ev, EV_SYN, SYN_REPORT, 0);

                if (!released && code < 128) {
                    char ch = shift ? g_scancode_shift[code] : g_scancode_ascii[code];
                    if (ch != 0) {
                        drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_INPUT, 1, (uint8_t)ch, 0, 0);
                    }
                }
            }
        }
    }
}

ROTEX_SYS_DRIVER_ENTRY(ps2_driver_main)
