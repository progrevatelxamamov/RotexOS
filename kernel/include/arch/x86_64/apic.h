/*
 * RotexOS - Local APIC, I/O APIC, PIT, and HPET Timer Subsystem
 *
 * Compatible with Windows 7 era xAPIC MMIO (0xFEE00000) as well as x2APIC,
 * legacy 8259 PIC masking, ACPI MADT I/O APIC routing, and PIT/HPET calibration.
 */

#ifndef ROTEX_ARCH_APIC_H
#define ROTEX_ARCH_APIC_H

#include <rotex/types.h>

void pic8259_disable(void);

/* Local APIC */
void     lapic_init_bsp(void);
void     lapic_init_ap(void);
uint32_t lapic_get_id(void);
void     lapic_eoi(void);
void     lapic_send_ipi(uint32_t dest_lapic_id, uint8_t vector);
void     lapic_broadcast_ipi(uint8_t vector, bool include_self);
void     lapic_timer_init(uint32_t hz);

/* I/O APIC & ACPI MADT interrupt routing */
void     madt_and_ioapic_init(void);
void     ioapic_route_gsi(uint32_t gsi, uint8_t vector, uint32_t dest_lapic_id,
                          bool active_low, bool level_triggered);
void     ioapic_route_isa_irq(uint8_t isa_irq, uint8_t vector, uint32_t dest_lapic_id);
uint32_t acpi_isa_irq_to_gsi(uint8_t isa_irq, bool *active_low, bool *level_trig);

/* Monotonic timekeeping (HPET / calibrated TSC / PIT fallback) */
void     time_init(void);
uint64_t time_nanoseconds_since_boot(void);
uint64_t time_monotonic_sec(void);
int64_t  time_realtime_sec(void);
void     time_get_realtime(int64_t *sec, int64_t *nsec);
void     time_set_realtime(int64_t sec, int64_t nsec);
void     time_get_monotonic(int64_t *sec, int64_t *nsec);
void     time_udelay(uint64_t usec);
void     time_mdelay(uint64_t msec);

#endif /* ROTEX_ARCH_APIC_H */
