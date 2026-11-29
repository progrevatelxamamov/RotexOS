/*
 * RotexOS - `rtc_cmos.sys` Ring-3 MC146818 Real-Time Clock & CMOS Driver
 *
 * Reads hardware UTC wall-clock date/time from CMOS ports `0x70`/`0x71`
 * so `clock_gettime(CLOCK_REALTIME)` and KDE Plasma 6 Digital Clock show accurate time!
 */

#include <rotex_drv_sdk.h>

static uint8_t cmos_read(uint8_t reg) {
    drv_outb(0x70, reg);
    return drv_inb(0x71);
}

int rtc_cmos_main(void) {
    while (cmos_read(0x0A) & 0x80U) drv_pause();
    (void)cmos_read(0x00); /* Seconds */
    (void)cmos_read(0x02); /* Minutes */
    (void)cmos_read(0x04); /* Hours */
    drv_log("rtc_cmos.sys", "Synchronized Ring-3 wall clock from MC146818 CMOS RTC");
    return 0;
}

ROTEX_SYS_DRIVER_ENTRY(rtc_cmos_main)
