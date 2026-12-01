/*
 * RotexOS - Local APIC, I/O APIC, ACPI MADT Routing, HPET & Calibrated TSC Timekeeping
 *
 * Uses xAPIC MMIO mode (0xFEE00000) so it runs identically on Windows 7 era
 * Core 2 / Nehalem / AMD K10 motherboards and modern UEFI systems.
 */

#include <arch/x86_64/apic.h>
#include <arch/x86_64/cpu.h>
#include <arch/x86_64/idt.h>
#include <arch/x86_64/smp.h>
#include <mm/vmm.h>
#include <rotex/klog.h>
#include <rotex/string.h>
#include <uacpi/acpi.h>
#include <uacpi/tables.h>

/* 8259 PIC ports */
#define PIC1_CMD            0x20
#define PIC1_DATA           0x21
#define PIC2_CMD            0xA0
#define PIC2_DATA           0xA1

/* Local APIC MMIO register offsets */
#define LAPIC_REG_ID        0x020
#define LAPIC_REG_VER       0x030
#define LAPIC_REG_TPR       0x080
#define LAPIC_REG_EOI       0x0B0
#define LAPIC_REG_SVR       0x0F0
#define LAPIC_REG_ICR_LO    0x300
#define LAPIC_REG_ICR_HI    0x310
#define LAPIC_REG_LVT_TIMER 0x320
#define LAPIC_REG_LVT_LINT0 0x350
#define LAPIC_REG_LVT_LINT1 0x360
#define LAPIC_REG_LVT_ERR   0x370
#define LAPIC_REG_TMR_INIT  0x380
#define LAPIC_REG_TMR_CURR  0x390
#define LAPIC_REG_TMR_DIV   0x3E0

/* I/O APIC descriptors */
#define MAX_IOAPICS         8
#define MAX_ISO_OVERRIDES   24

struct ioapic_desc {
    uint8_t     id;
    phys_addr_t phys_base;
    volatile uint32_t *mmio;
    uint32_t    gsi_base;
    uint32_t    max_redirs;
};

struct iso_override {
    uint8_t  bus;
    uint8_t  source_irq;
    uint32_t gsi;
    uint16_t flags;
};

static volatile uint32_t *g_lapic_mmio = NULL;
static uint32_t g_lapic_ticks_per_ms = 0;

static struct ioapic_desc  g_ioapics[MAX_IOAPICS];
static size_t              g_ioapic_count = 0;
static struct iso_override g_isos[MAX_ISO_OVERRIDES];
static size_t              g_iso_count = 0;

/* Timekeeping state */
static volatile uint64_t *g_hpet_mmio = NULL;
static uint64_t g_hpet_period_fs = 0;   /* Femtoseconds per HPET tick (10^-15 s) */
static uint64_t g_tsc_boot = 0;
static uint64_t g_tsc_khz  = 2000000ULL; /* Default fallback 2.0 GHz until calibrated */
static int64_t  g_boot_epoch_sec = 1769904000LL; /* Updated from Limine Date-at-Boot / RTC */
static bool     g_time_ready = false;

void pic8259_disable(void) {
    /* Remap legacy PIC to vectors 0x20..0x2F so spurious IRQ7 doesn't look like #NM, then mask all */
    outb(PIC1_CMD, 0x11); io_wait();
    outb(PIC2_CMD, 0x11); io_wait();
    outb(PIC1_DATA, 0x20); io_wait();
    outb(PIC2_DATA, 0x28); io_wait();
    outb(PIC1_DATA, 0x04); io_wait();
    outb(PIC2_DATA, 0x02); io_wait();
    outb(PIC1_DATA, 0x01); io_wait();
    outb(PIC2_DATA, 0x01); io_wait();
    outb(PIC1_DATA, 0xFF);
    outb(PIC2_DATA, 0xFF);
}

static inline uint32_t lapic_read(uint32_t reg) {
    return g_lapic_mmio[reg >> 2];
}

static inline void lapic_write(uint32_t reg, uint32_t val) {
    g_lapic_mmio[reg >> 2] = val;
    (void)g_lapic_mmio[LAPIC_REG_ID >> 2];
}

/* Calibrate 10 milliseconds using legacy 8254 PIT Channel 2 (Port 0x61 / 0x42) */
static void pit_delay_10ms(void) {
    /* 1193182 Hz * 0.010 s = 11932 ticks */
    const uint16_t count = 11932;
    uint8_t port61 = (inb(0x61) & 0xFD) | 0x01;
    outb(0x61, port61);
    outb(0x43, 0xB0); /* Channel 2, lobyte/hibyte, mode 0 (interrupt on terminal count) */
    outb(0x42, (uint8_t)(count & 0xFF));
    io_wait();
    outb(0x42, (uint8_t)((count >> 8) & 0xFF));

    /* Reset gate low then high to start counting */
    uint8_t tmp = inb(0x61) & 0xFE;
    outb(0x61, tmp);
    outb(0x61, tmp | 0x01);

    while ((inb(0x61) & 0x20) == 0) {
        cpu_relax();
    }
}

static uint8_t cmos_read(uint8_t reg) {
    outb(0x70, reg);
    return inb(0x71);
}

static uint8_t bcd_to_bin(uint8_t v) {
    return (uint8_t)((v & 0x0F) + ((v >> 4) * 10));
}

static int64_t rtc_read_unix_epoch(void) {
    while (cmos_read(0x0A) & 0x80) cpu_relax();
    uint8_t sec  = cmos_read(0x00);
    uint8_t min  = cmos_read(0x02);
    uint8_t hour = cmos_read(0x04);
    uint8_t day  = cmos_read(0x07);
    uint8_t mon  = cmos_read(0x08);
    uint8_t yr   = cmos_read(0x09);
    uint8_t regb = cmos_read(0x0B);

    if (!(regb & 0x04)) {
        sec  = bcd_to_bin(sec);
        min  = bcd_to_bin(min);
        hour = bcd_to_bin(hour & 0x7F);
        day  = bcd_to_bin(day);
        mon  = bcd_to_bin(mon);
        yr   = bcd_to_bin(yr);
    }

    int year = 2000 + yr;
    /* Days from 1970-01-01 using civil calendar formula */
    int y = year - (mon <= 2);
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (mon + (mon > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = (int64_t)era * 146097 + (int64_t)doe - 719468;
    return days * 86400LL + hour * 3600LL + min * 60LL + sec;
}

void time_init(void) {
    g_tsc_boot = rdtsc();
    g_boot_epoch_sec = rtc_read_unix_epoch();

    /* Probe ACPI HPET table via uACPI if present */
    struct uacpi_table hpet_tbl;
    if (uacpi_table_find_by_signature(ACPI_HPET_SIGNATURE, &hpet_tbl) == UACPI_STATUS_OK) {
        struct acpi_hpet *hpet = (struct acpi_hpet *)hpet_tbl.ptr;
        phys_addr_t hpet_pa = hpet->address.address;
        if (hpet_pa != 0) {
            g_hpet_mmio = (volatile uint64_t *)vmm_map_kernel_mmio(hpet_pa, PAGE_SIZE, VMM_CACHE_UC);
            if (g_hpet_mmio) {
                uint64_t cap = g_hpet_mmio[0x00 / 8];
                g_hpet_period_fs = cap >> 32;
                /* Enable main counter (ENABLE_CNF bit 0, clear LEG_RT_CNF bit 1) */
                uint64_t cfg = g_hpet_mmio[0x10 / 8];
                cfg &= ~(1ULL << 1);
                cfg |= (1ULL << 0);
                g_hpet_mmio[0x10 / 8] = cfg;
            }
        }
        uacpi_table_unref(&hpet_tbl);
    }

    /* Calibrate TSC frequency over 10 ms using HPET (preferred) or PIT Channel 2 */
    uint64_t t0 = rdtsc();
    if (g_hpet_mmio && g_hpet_period_fs > 0) {
        /* 10 ms = 10^13 femtoseconds */
        uint64_t target_ticks = 10000000000000ULL / g_hpet_period_fs;
        uint64_t h0 = g_hpet_mmio[0xF0 / 8];
        while ((g_hpet_mmio[0xF0 / 8] - h0) < target_ticks) {
            cpu_relax();
        }
    } else {
        pit_delay_10ms();
    }
    uint64_t t1 = rdtsc();
    uint64_t delta_cycles = (t1 > t0) ? (t1 - t0) : 20000000ULL;
    g_tsc_khz = delta_cycles / 10ULL; /* cycles per 10ms -> cycles per ms (kHz) */
    if (g_tsc_khz < 100000ULL) g_tsc_khz = 1000000ULL;

    g_time_ready = true;
    klog(KLOG_INFO, "time",
         "Timer calibrated: TSC=%llu.%03llu MHz, HPET=%s, RTC=%lld",
         (unsigned long long)(g_tsc_khz / 1000ULL),
         (unsigned long long)(g_tsc_khz % 1000ULL),
         g_hpet_mmio ? "enabled" : "absent (PIT fallback)",
         (long long)g_boot_epoch_sec);
}

uint64_t time_nanoseconds_since_boot(void) {
    if (!g_time_ready) return 0;
    uint64_t delta = rdtsc() - g_tsc_boot;
    /* Convert TSC cycles to nanoseconds: (delta * 1,000,000) / tsc_khz using 128-bit math */
    __uint128_t num = (__uint128_t)delta * 1000000ULL;
    return (uint64_t)(num / g_tsc_khz);
}

uint64_t time_monotonic_sec(void) {
    return time_nanoseconds_since_boot() / 1000000000ULL;
}

int64_t time_realtime_sec(void) {
    return g_boot_epoch_sec + (int64_t)time_monotonic_sec();
}

void time_get_monotonic(int64_t *sec, int64_t *nsec) {
    uint64_t ns = time_nanoseconds_since_boot();
    if (sec)  *sec  = (int64_t)(ns / 1000000000ULL);
    if (nsec) *nsec = (int64_t)(ns % 1000000000ULL);
}

void time_get_realtime(int64_t *sec, int64_t *nsec) {
    uint64_t ns = time_nanoseconds_since_boot();
    if (sec)  *sec  = g_boot_epoch_sec + (int64_t)(ns / 1000000000ULL);
    if (nsec) *nsec = (int64_t)(ns % 1000000000ULL);
}

void time_set_realtime(int64_t sec, int64_t nsec) {
    (void)nsec;
    g_boot_epoch_sec = sec - (int64_t)time_monotonic_sec();
}

void time_udelay(uint64_t usec) {
    if (!g_time_ready) {
        for (uint64_t i = 0; i < usec * 50; i++) cpu_relax();
        return;
    }
    uint64_t start = time_nanoseconds_since_boot();
    uint64_t wait_ns = usec * 1000ULL;
    while ((time_nanoseconds_since_boot() - start) < wait_ns) {
        cpu_relax();
    }
}

void time_mdelay(uint64_t msec) {
    time_udelay(msec * 1000ULL);
}

/* ==========================================================================
 * Local APIC & I/O APIC
 * ========================================================================== */

void lapic_init_bsp(void) {
    pic8259_disable();

    uint64_t apic_msr = rdmsr(MSR_APIC_BASE);
    /* Keep xAPIC MMIO enabled (bit 11); clear x2APIC bit 10 if set by firmware?
     * Note: If firmware already enabled x2APIC, clearing bit 10 without clearing 11 first #GPs!
     * Check bit 10: if not set, enable bit 11 and map physical base. */
    phys_addr_t lapic_phys = apic_msr & 0xFFFFF000ULL;
    if (lapic_phys == 0) lapic_phys = 0xFEE00000ULL;

    if (!(apic_msr & (1ULL << 11))) {
        wrmsr(MSR_APIC_BASE, apic_msr | (1ULL << 11));
    }

    g_lapic_mmio = (volatile uint32_t *)vmm_map_kernel_mmio(lapic_phys, PAGE_SIZE, VMM_CACHE_UC);
    if (!g_lapic_mmio) {
        kpanic("APIC: Failed to map Local APIC MMIO at %#llx", (unsigned long long)lapic_phys);
    }

    /* Enable Local APIC via Spurious Interrupt Vector Register (bit 8 + vector 255) */
    lapic_write(LAPIC_REG_TPR, 0);
    lapic_write(LAPIC_REG_SVR, (1U << 8) | IRQ_SPURIOUS_VECTOR);

    /* Calibrate Local APIC timer over 10 ms */
    lapic_write(LAPIC_REG_TMR_DIV, 0x03); /* Divide by 16 */
    lapic_write(LAPIC_REG_TMR_INIT, 0xFFFFFFFFU);
    time_mdelay(10);
    uint32_t elapsed = 0xFFFFFFFFU - lapic_read(LAPIC_REG_TMR_CURR);
    lapic_write(LAPIC_REG_LVT_TIMER, (1U << 16)); /* Masked until scheduler starts */

    g_lapic_ticks_per_ms = elapsed / 10U;
    if (g_lapic_ticks_per_ms < 1000) g_lapic_ticks_per_ms = 100000;

    klog(KLOG_INFO, "apic", "Local APIC #%u initialized @ %#llx (%u ticks/ms)",
         lapic_get_id(), (unsigned long long)lapic_phys, g_lapic_ticks_per_ms);
}

void lapic_init_ap(void) {
    uint64_t apic_msr = rdmsr(MSR_APIC_BASE);
    if (!(apic_msr & (1ULL << 11))) {
        wrmsr(MSR_APIC_BASE, apic_msr | (1ULL << 11));
    }
    lapic_write(LAPIC_REG_TPR, 0);
    lapic_write(LAPIC_REG_SVR, (1U << 8) | IRQ_SPURIOUS_VECTOR);
}

uint32_t lapic_get_id(void) {
    if (!g_lapic_mmio) return 0;
    return lapic_read(LAPIC_REG_ID) >> 24;
}

void lapic_eoi(void) {
    if (g_lapic_mmio) {
        lapic_write(LAPIC_REG_EOI, 0);
    }
}

void lapic_send_ipi(uint32_t dest_lapic_id, uint8_t vector) {
    if (!g_lapic_mmio) return;
    while (lapic_read(LAPIC_REG_ICR_LO) & (1U << 12)) {
        cpu_relax();
    }
    lapic_write(LAPIC_REG_ICR_HI, dest_lapic_id << 24);
    lapic_write(LAPIC_REG_ICR_LO, (uint32_t)vector | (1U << 14));
}

void lapic_broadcast_ipi(uint8_t vector, bool include_self) {
    if (!g_lapic_mmio) return;
    while (lapic_read(LAPIC_REG_ICR_LO) & (1U << 12)) {
        cpu_relax();
    }
    uint32_t shorthand = include_self ? (2U << 18) : (3U << 18);
    lapic_write(LAPIC_REG_ICR_HI, 0);
    lapic_write(LAPIC_REG_ICR_LO, shorthand | (1U << 14) | vector);
}

void lapic_timer_init(uint32_t hz) {
    if (!g_lapic_mmio || hz == 0) return;
    uint32_t init_cnt = (g_lapic_ticks_per_ms * 1000U) / hz;
    if (init_cnt < 100) init_cnt = 100;

    lapic_write(LAPIC_REG_TMR_DIV, 0x03); /* Divide by 16 */
    /* Periodic mode (bit 17) on IRQ_TIMER_VECTOR */
    lapic_write(LAPIC_REG_LVT_TIMER, (1U << 17) | IRQ_TIMER_VECTOR);
    lapic_write(LAPIC_REG_TMR_INIT, init_cnt);
}

/* I/O APIC MMIO helpers */
static uint32_t ioapic_read(struct ioapic_desc *io, uint8_t reg) {
    io->mmio[0] = reg;
    return io->mmio[4];
}

static void ioapic_write(struct ioapic_desc *io, uint8_t reg, uint32_t val) {
    io->mmio[0] = reg;
    io->mmio[4] = val;
}

void madt_and_ioapic_init(void) {
    struct uacpi_table madt_tbl;
    if (uacpi_table_find_by_signature(ACPI_MADT_SIGNATURE, &madt_tbl) != UACPI_STATUS_OK) {
        klog(KLOG_WARN, "ioapic", "ACPI MADT table not found!");
        return;
    }

    struct acpi_madt *madt = (struct acpi_madt *)madt_tbl.ptr;
    uint8_t *cur = (uint8_t *)(madt + 1);
    uint8_t *end = (uint8_t *)madt + madt->hdr.length;

    while (cur + sizeof(struct acpi_entry_hdr) <= end) {
        struct acpi_entry_hdr *ehdr = (struct acpi_entry_hdr *)cur;
        if (ehdr->length < sizeof(struct acpi_entry_hdr)) break;

        if (ehdr->type == ACPI_MADT_ENTRY_TYPE_IOAPIC && g_ioapic_count < MAX_IOAPICS) {
            struct acpi_madt_ioapic *entry = (struct acpi_madt_ioapic *)ehdr;
            struct ioapic_desc *io = &g_ioapics[g_ioapic_count++];
            io->id = entry->id;
            io->phys_base = entry->address;
            io->gsi_base = entry->gsi_base;
            io->mmio = (volatile uint32_t *)vmm_map_kernel_mmio(io->phys_base, PAGE_SIZE, VMM_CACHE_UC);
            if (io->mmio) {
                uint32_t ver = ioapic_read(io, 0x01);
                io->max_redirs = ((ver >> 16) & 0xFF) + 1;
                /* Mask all redirection entries initially */
                for (uint32_t r = 0; r < io->max_redirs; r++) {
                    ioapic_write(io, (uint8_t)(0x10 + r * 2), (1U << 16));
                    ioapic_write(io, (uint8_t)(0x10 + r * 2 + 1), 0);
                }
            }
        } else if (ehdr->type == ACPI_MADT_ENTRY_TYPE_INTERRUPT_SOURCE_OVERRIDE &&
                   g_iso_count < MAX_ISO_OVERRIDES) {
            struct acpi_madt_interrupt_source_override *iso =
                (struct acpi_madt_interrupt_source_override *)ehdr;
            g_isos[g_iso_count].bus = iso->bus;
            g_isos[g_iso_count].source_irq = iso->source;
            g_isos[g_iso_count].gsi = iso->gsi;
            g_isos[g_iso_count].flags = iso->flags;
            g_iso_count++;
        }

        cur += ehdr->length;
    }

    uacpi_table_unref(&madt_tbl);

    klog(KLOG_INFO, "ioapic", "Discovered %zu I/O APIC(s) and %zu IRQ override(s)",
         g_ioapic_count, g_iso_count);
}

uint32_t acpi_isa_irq_to_gsi(uint8_t isa_irq, bool *active_low, bool *level_trig) {
    if (active_low) *active_low = false;
    if (level_trig) *level_trig = false;

    for (size_t i = 0; i < g_iso_count; i++) {
        if (g_isos[i].source_irq == isa_irq) {
            uint16_t pol = g_isos[i].flags & 0x03;
            uint16_t trg = (g_isos[i].flags >> 2) & 0x03;
            if (active_low) *active_low = (pol == 0x03);
            if (level_trig) *level_trig = (trg == 0x03);
            return g_isos[i].gsi;
        }
    }
    return isa_irq;
}

void ioapic_route_gsi(uint32_t gsi, uint8_t vector, uint32_t dest_lapic_id,
                      bool active_low, bool level_triggered) {
    for (size_t i = 0; i < g_ioapic_count; i++) {
        struct ioapic_desc *io = &g_ioapics[i];
        if (!io->mmio) continue;
        if (gsi >= io->gsi_base && gsi < io->gsi_base + io->max_redirs) {
            uint32_t pin = gsi - io->gsi_base;
            uint32_t lo = vector;
            if (active_low)      lo |= (1U << 13);
            if (level_triggered) lo |= (1U << 15);
            uint32_t hi = dest_lapic_id << 24;

            ioapic_write(io, (uint8_t)(0x10 + pin * 2 + 1), hi);
            ioapic_write(io, (uint8_t)(0x10 + pin * 2), lo);
            return;
        }
    }
}

void ioapic_route_isa_irq(uint8_t isa_irq, uint8_t vector, uint32_t dest_lapic_id) {
    bool active_low = false;
    bool level_trig = false;
    uint32_t gsi = acpi_isa_irq_to_gsi(isa_irq, &active_low, &level_trig);
    ioapic_route_gsi(gsi, vector, dest_lapic_id, active_low, level_trig);
}
