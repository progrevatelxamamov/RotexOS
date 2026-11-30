/*
 * RotexOS - Built-in ACPI Subsystem (Powered by uACPI)
 *
 * Per architecture specification, ACPI is the sole hardware discovery and AML
 * interpreter driver compiled directly into the kernel image. All peripheral
 * hardware drivers live as loadable Ring-3 `.sys` modules.
 */

#ifndef ROTEX_ACPI_H
#define ROTEX_ACPI_H

#include <rotex/types.h>

struct limine_rsdp_response;

/* PCI ECAM (MCFG) segment descriptor discovered via ACPI */
struct acpi_mcfg_segment {
    uint64_t base_phys;
    uint16_t segment;
    uint8_t  start_bus;
    uint8_t  end_bus;
    void    *mapped_virt;
};

/* Early RSDP registration & bare-metal table access (MADT, HPET, MCFG, FADT) */
void     acpi_early_init(struct limine_rsdp_response *rsdp_resp);

/* Full uACPI AML interpreter, namespace load, _PIC(APIC), GPEs, and events */
int      acpi_subsystem_init_full(void);

/* Power management & ACPI Laptop Sensors (Battery, Thermal, Backlight, Suspend) */
int      acpi_poweroff(void);
int      acpi_reboot(void);
int      acpi_suspend_s3(void);
int      acpi_format_proc_info(char *buf, size_t max_len);
int      acpi_get_battery_percent(void);
int      acpi_set_backlight_percent(int pct);

/* Discovered MCFG PCIe ECAM regions */
size_t   acpi_get_mcfg_segments(const struct acpi_mcfg_segment **out_segs);

/* PCI config space access (ECAM if available, legacy CF8/CFC fallback for Win7 PCs) */
uint32_t pci_cfg_read32(uint16_t seg, uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset);
uint16_t pci_cfg_read16(uint16_t seg, uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset);
uint8_t  pci_cfg_read8 (uint16_t seg, uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset);

void     pci_cfg_write32(uint16_t seg, uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset, uint32_t val);
void     pci_cfg_write16(uint16_t seg, uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset, uint16_t val);
void     pci_cfg_write8 (uint16_t seg, uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset, uint8_t val);

#endif /* ROTEX_ACPI_H */
