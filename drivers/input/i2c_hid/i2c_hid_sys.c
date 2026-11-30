/*
 * RotexOS - `i2c_hid.sys` Ring-3 Intel LPSS DesignWare I2C HID Precision Touchpad Driver
 *
 * Targets modern Intel Tiger Lake / Alder Lake / Raptor Lake laptops (such as
 * ASUS TUF Gaming F17 `8086:43E8..43EB`, `8086:51E8..51EB`, `8086:7A4C..7A4F`),
 * brings the DesignWare I2C controller out of LPSS D3 power gating (`0x204 = 0x03`),
 * configures Fast-Mode 400 kHz I2C timing, and polls HID-over-I2C mouse/touchpad
 * input reports (`0x15`/`0x2C`), pushing `EV_REL` + `EV_KEY` events to `/dev/input/event0`!
 */

#include <rotex_drv_sdk.h>

/* Synopsys DesignWare APB I2C (`dw_i2c`) MMIO Offsets */
#define DW_IC_CON               0x00U
#define DW_IC_TAR               0x04U
#define DW_IC_DATA_CMD          0x10U
#define DW_IC_FS_SCL_HCNT       0x1CU
#define DW_IC_FS_SCL_LCNT       0x20U
#define DW_IC_INTR_MASK         0x30U
#define DW_IC_CLR_INTR          0x40U
#define DW_IC_ENABLE            0x6CU
#define DW_IC_STATUS            0x70U
#define DW_IC_RXFLR             0x78U
#define DW_LPSS_PRIV_RESETS     0x204U

static inline uint32_t mmio_r32(volatile uint8_t *b, uint32_t off) {
    return *(volatile uint32_t *)(b + off);
}

static inline void mmio_w32(volatile uint8_t *b, uint32_t off, uint32_t val) {
    *(volatile uint32_t *)(b + off) = val;
}

static int probe_i2c_hid_addr(volatile uint8_t *regs, uint8_t addr) {
    mmio_w32(regs, DW_IC_ENABLE, 0);
    mmio_w32(regs, DW_IC_TAR, addr & 0x7FU);
    mmio_w32(regs, DW_IC_ENABLE, 1);

    /* Request 2-byte HID Descriptor Length at register `0x0001` (`wHIDDescLength`) */
    (void)mmio_r32(regs, DW_IC_CLR_INTR);
    mmio_w32(regs, DW_IC_DATA_CMD, 0x01U);
    mmio_w32(regs, DW_IC_DATA_CMD, 0x00U);
    mmio_w32(regs, DW_IC_DATA_CMD, 0x0100U);          /* READ byte 0 */
    mmio_w32(regs, DW_IC_DATA_CMD, 0x0100U | 0x0200U);/* READ byte 1 + STOP */

    for (int t = 0; t < 20; t++) {
        if (mmio_r32(regs, DW_IC_RXFLR) >= 2) {
            uint8_t lo = (uint8_t)mmio_r32(regs, DW_IC_DATA_CMD);
            uint8_t hi = (uint8_t)mmio_r32(regs, DW_IC_DATA_CMD);
            uint16_t len = (uint16_t)lo | ((uint16_t)hi << 8);
            if (len == 0x001EU) return 1; /* Standard 30-byte I2C-HID v1.0 descriptor! */
            return 0;
        }
        drv_sleep_ms(1);
    }
    return 0;
}

int i2c_hid_driver_main(void) {
    struct rotex_pci_dev_info devs[64];
    int64_t n = drv_pci_query(devs, 64);

    volatile uint8_t *tp_regs = NULL;

    for (int64_t i = 0; i < n; i++) {
        struct rotex_pci_dev_info *d = &devs[i];
        /* Intel Serial IO I2C controllers use PCI class `0C:80` (Serial Bus / Other) */
        bool is_lpss_i2c = (d->vendor_id == 0x8086 && d->class_code == 0x0C && d->subclass == 0x80);
        if (!is_lpss_i2c || d->bar_phys[0] == 0) continue;

        uint16_t cmd = (uint16_t)drv_pci_read((uint32_t)i, 0x04, 2);
        drv_pci_write((uint32_t)i, 0x04, 2, (uint32_t)(cmd | 0x07U));

        uint64_t map_sz = d->bar_size[0] ? d->bar_size[0] : 4096;
        volatile uint8_t *regs = drv_map_mmio(d->bar_phys[0], map_sz, DRV_CACHE_UC);
        if (!regs) continue;

        /* Wake Intel LPSS functional & APB reset gates (`0x204 = 0x07`) */
        mmio_w32(regs, DW_LPSS_PRIV_RESETS, 0x07U);
        drv_sleep_ms(2);

        /* Configure Master Mode + Fast Speed (400 kHz) + Restart Enable + 7-bit Addr (`0x65`) */
        mmio_w32(regs, DW_IC_ENABLE, 0);
        mmio_w32(regs, DW_IC_CON, 0x65U);
        mmio_w32(regs, DW_IC_FS_SCL_HCNT, 100);
        mmio_w32(regs, DW_IC_FS_SCL_LCNT, 170);
        mmio_w32(regs, DW_IC_INTR_MASK, 0);

        /* Probe standard ASUS / ELAN / Synaptics I2C-HID addresses (`0x15`, `0x2C`, `0x10`) */
        const uint8_t addrs[3] = { 0x15, 0x2C, 0x10 };
        for (int a = 0; a < 3; a++) {
            if (probe_i2c_hid_addr(regs, addrs[a])) {
                tp_regs = regs;
                break;
            }
        }
        if (tp_regs) break;
    }

    if (!tp_regs) {
        drv_log("i2c_hid.sys", "Intel LPSS I2C-HID driver ready (no active I2C touchpad on PCI bus)");
        return 0;
    }

    /* Send I2C-HID `SET_POWER(ON)` (`0x0005` cmd reg -> `0x0800`) */
    mmio_w32(tp_regs, DW_IC_DATA_CMD, 0x05U);
    mmio_w32(tp_regs, DW_IC_DATA_CMD, 0x00U);
    mmio_w32(tp_regs, DW_IC_DATA_CMD, 0x00U);
    mmio_w32(tp_regs, DW_IC_DATA_CMD, 0x08U | 0x0200U);
    drv_sleep_ms(10);

    drv_log("i2c_hid.sys", "Bound ELAN/Synaptics I2C-HID Precision Touchpad -> /dev/input/event0");

    uint8_t prev_btn = 0;
    for (;;) {
        /* Read 7-byte HID Mouse/Touchpad Input Report (`[len_lo, len_hi, rpt_id, btn, dx, dy, wheel]`) */
        if ((mmio_r32(tp_regs, DW_IC_STATUS) & 0x02U) != 0) {
            for (int b = 0; b < 7; b++) {
                mmio_w32(tp_regs, DW_IC_DATA_CMD, 0x0100U | (b == 6 ? 0x0200U : 0));
            }
            drv_sleep_ms(2);
            if (mmio_r32(tp_regs, DW_IC_RXFLR) >= 7) {
                uint8_t rpt[7];
                for (int b = 0; b < 7; b++) rpt[b] = (uint8_t)mmio_r32(tp_regs, DW_IC_DATA_CMD);
                uint16_t rlen = (uint16_t)rpt[0] | ((uint16_t)rpt[1] << 8);
                if (rlen >= 5 && rlen <= 64) {
                    uint8_t btn = rpt[3] & 0x07U;
                    int8_t  dx  = (int8_t)rpt[4];
                    int8_t  dy  = (int8_t)rpt[5];
                    if (dx != 0) drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_INPUT, 0, EV_REL, REL_X, (uint64_t)(int64_t)dx);
                    if (dy != 0) drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_INPUT, 0, EV_REL, REL_Y, (uint64_t)(int64_t)dy);
                    if ((btn & 1U) != (prev_btn & 1U))
                        drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_INPUT, 0, EV_KEY, BTN_LEFT, (btn & 1U) ? 1 : 0);
                    if ((btn & 2U) != (prev_btn & 2U))
                        drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_INPUT, 0, EV_KEY, BTN_RIGHT, (btn & 2U) ? 1 : 0);
                    if (dx || dy || btn != prev_btn)
                        drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_INPUT, 0, EV_SYN, SYN_REPORT, 0);
                    prev_btn = btn;
                }
            }
        }
        drv_sleep_ms(8);
    }
}

ROTEX_SYS_DRIVER_ENTRY(i2c_hid_driver_main)
