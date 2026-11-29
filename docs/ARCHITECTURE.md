# RotexOS Architecture & Ring-3 `.sys` Driver Model

## 1. Shared Ring-3 Cauldron ("All in One Pot in Ring 3")

RotexOS partitions the 64-bit canonical virtual address space as follows:

- `0x0000000000400000` – `0x00007F7FFFFFFFFF` (`PML4[0..254]`): Per-process Linux userspace (`ET_EXEC`, PIE `ET_DYN`, `/lib64/ld-linux-x86-64.so.2`, heap `brk`, anonymous `mmap`, user stacks, and the `vDSO` page at `0x00007F0000000000`).
- `0x00007F8000000000` – `0x00007FFFFFFFFFFF` (`PML4[255]`): **The Shared Ring-3 Cauldron**, mapped across Ring-3 contexts:
  - `0x00007F8000000000+`: Dynamically relocated `.sys` hardware driver images (`ahci.sys`, `nvme.sys`, `xhci.sys`, `ehci.sys`, `hda.sys`, `e1000.sys`, `gop_drm.sys`, etc.)
  - `0x00007FA000000000+`: Uncached (`PCD|PWT`) & Write-Combining (`WC`) PCI BAR MMIO apertures
  - `0x00007FC000000000+`: Physically contiguous DMA descriptor rings & zero-copy I/O buffers
  - `0x00007FE000000000+`: Wayland `memfd_create` / `DRM_IOCTL_MODE_MAP_DUMB` shared pixel buffers
- `0xFFFF800000000000+` (`PML4[256..511]`): Ring-0 Kernel HHDM, PMM/VMM, 32-priority SMP scheduler, built-in **uACPI** AML runtime, VFS/Ext4, and Linux syscall dispatcher.

## 2. Built-in ACPI + External `.sys` Hardware Drivers

- **ACPI** (`kernel/src/acpi/uacpi_glue.c`) is compiled directly into `kernel/bin/kernel` using **uACPI**, providing early `MADT` (SMP Local APIC + I/O APIC + IRQ overrides) and `MCFG` (PCIe ECAM) discovery before scheduling starts, followed by full AML namespace initialization, SCI interrupt routing, and S5 power management.
- **All other hardware drivers** live in `drivers/` and compile into standalone position-independent `.sys` binaries (`drivers/bin/*.sys`). Each `.sys` thread runs in Ring 3 (`CS=0x23`, `SS=0x1B`, `RFLAGS.IOPL=3`) and interacts with hardware via direct port I/O, mapped BAR MMIO, DMA rings, and fast driver syscalls (`0x1000..0x100A`).

## 3. Windows 7-Era PC Compatibility Checklist

1. **ISA Baseline**: `-march=x86-64` only — no AVX, AVX2, BMI1/2, FSGSBASE, INVPCID, PCID, SMEP, or SMAP instructions are required. Optional extensions are enabled only when advertised by CPUID.
2. **Firmware**: Boots on both 2009–2013 Legacy BIOS CSM motherboards and 64-bit/32-bit UEFI systems via Limine.
3. **Storage**: Covers BIOS "IDE Compatibility Mode" (`ata_piix.sys`), SATA II/III AHCI (`ahci.sys`), USB 2.0/3.0 boot media (`ehci.sys` / `xhci.sys` + `usb_storage.sys`), and PCIe NVMe (`nvme.sys`).
4. **Audio & LAN**: Covers Realtek ALC / Intel ICH HD Audio (`hda.sys`) + legacy AC'97 (`ac97.sys`), and Realtek RTL8111/8168/8169/8139 (`rtl8169.sys`) + Intel PRO/1000 (`e1000.sys`).
