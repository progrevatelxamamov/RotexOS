# RotexOS

**RotexOS** is a 64-bit (`x86_64`) personal Unix-like operating system built on the **Limine** boot protocol, engineered around a **Shared Ring-3 Cauldron ("All in One Pot in Ring 3")** architecture with a **built-in kernel ACPI subsystem (`uACPI`)**, **19 dynamically loaded Ring-3 `.sys` hardware drivers**, full **Linux `x86_64` ELF64 & Syscall ABI compatibility**, and hardware compatibility spanning **Windows 7-era PCs (c. 2009–2013 Core 2 / Nehalem / Sandy Bridge / Ivy Bridge, Legacy BIOS & UEFI)** up to modern NVMe/xHCI/UEFI GOP workstations — designed to mount an **Arch Linux** Ext4 disk and run **KDE Plasma 6 (Wayland)**.

---

## Architectural Highlights

| Subsystem | Design in RotexOS |
|---|---|
| **Bootloader** | **Limine** (Protocol Revision 6 — BIOS + 64-bit/32-bit UEFI GOP, SMP MP startup, HHDM, boot modules) |
| **Ring-3 Cauldron ("One Pot")** | `PML4[255]` (`0x00007F8000000000` – `0x00007FFFFFFFFFFF`) is shared across Ring-3 contexts: `.sys` driver code (`0x7F80...`), PCI BAR MMIO (`0x7FA0...`), zero-copy DMA rings (`0x7FC0...`), and Wayland `memfd` shared memory (`0x7FE0...`) |
| **Built-in Kernel ACPI** | Full AML interpreter & table manager via integrated **uACPI** (`MADT` LAPIC/IOAPIC/ISO routing, `MCFG` PCIe ECAM, `FADT`, ACPI S5 poweroff/reset, SCI handling) |
| **Modular `.sys` Drivers** | Every non-ACPI hardware driver is a standalone position-independent ELF64 **`.sys`** binary executing in Ring 3 (`CPL=3`, `IOPL=3`) loaded from Limine boot modules or dynamically from `/System/Drivers/*.sys` & `/lib/modules/*.sys` |
| **Linux Driver Shim (`lkcompat`)** | Built-in `struct pci_driver` / `pci_register_driver` / `pci_iomap` / `dma_alloc_coherent` compatibility layer (`drivers/include/rotex_drv_sdk.h`), demonstrated by `e1000.sys` and `rtl8169.sys` |
| **SMP & 32-Priority Scheduler** | Full multi-core AP bringup (`per_cpu` `GS.BASE`), **32 priority levels (`0..31`)** with `O(1)` 32-bit `tzcnt`/`bsf` bitmap runqueues per CPU, preemptive 250 Hz LAPIC timer, cross-CPU IPIs, TLB shootdowns, and idle work-stealing |
| **Windows 7-Era PC Support** | Compiled strictly for baseline `x86-64` (`-march=x86-64`, zero mandatory AVX/AVX2/FSGSBASE/INVPCID/SMEP/SMAP); runtime CPUID probing; Legacy BIOS + PIC 8259 + PIT calibration fallback; IDE (`ata_piix.sys`), AHCI (`ahci.sys`), EHCI (`ehci.sys`), UHCI/OHCI (`uhci_ohci.sys`), PS/2 (`ps2.sys`), AC'97 (`ac97.sys`), Intel HDA (`hda.sys`), Realtek `rtl8169.sys`, Intel `e1000.sys` |
| **Dynamic ELF64 + vDSO** | Loads static & dynamically linked PIE/non-PIE ELF64 binaries (`PT_INTERP` `/lib64/ld-linux-x86-64.so.2`), full System V AMD64 `auxv` (`AT_PHDR`, `AT_ENTRY`, `AT_BASE`, `AT_RANDOM`, `AT_SYSINFO_EHDR` vDSO page), and `arch_prctl(ARCH_SET_FS)` TLS |
| **Linux Syscall & Wayland IPC** | ~115 Linux `x86_64` syscalls including `clone`/`fork`/`vfork`/`execve`/`wait4`, `mmap`/`mprotect`/`mremap`/`brk`/`memfd_create`, `AF_UNIX` domain sockets with **`SCM_RIGHTS` file-descriptor passing** (required by Wayland), `epoll`, `eventfd2`, `timerfd`, `signalfd4`, `futex`, `poll`/`ppoll`/`pselect6`, `statx`, `getdents64`, `chroot` |
| **KDE Plasma 6 Subsystems** | **Video**: `/dev/dri/card0` DRM/KMS (`DRM_IOCTL_MODE_GETRESOURCES`, `CREATE_DUMB`, `MAP_DUMB`, `ADDFB`, `SETCRTC`, `PAGE_FLIP`) + `/dev/fb0`; **Input**: `/dev/input/event*` Linux `evdev` for `libinput`; **Audio**: `/dev/snd/pcmC0D0p`, `/dev/snd/controlC0`, `/dev/dsp` (48 kHz 16-bit Stereo DMA); **Network**: `AF_INET` TCP/UDP/ICMP/ARP/Ethernet + loopback; **Storage**: GPT/MBR + Ext4 VFS mount at `/mnt/arch` |

---

## Repository Layout

```text
RotexOS/
├── GNUmakefile                 # Top-level build system (kernel + 19 .sys drivers + init + ISO/HDD)
├── limine.conf                 # Limine bootloader configuration with .sys module list
├── kernel/                     # Ring-0 Micro-Hybrid Core + Built-in uACPI + Subsystems
│   ├── include/
│   │   ├── abi/linux/          # Linux x86_64 syscall ABI & POSIX structures
│   │   ├── arch/x86_64/        # CPUID, GDT/TSS, IDT, LAPIC/IOAPIC, SMP per-CPU state
│   │   ├── exec/               # ELF64 + PT_INTERP dynamic linker & vDSO definitions
│   │   ├── fs/                 # VFS, devtmpfs, procfs, sysfs, tmpfs, Ext4 driver
│   │   ├── mm/                 # Bitmap PMM, Slab/Heap, 4-level VMM & Shared Ring-3 Pot
│   │   ├── rotex/              # Core types, spinlocks/mutexes/semaphores, klog, uACPI API
│   │   ├── sched/              # 32-priority O(1) SMP preemptive scheduler
│   │   ├── subsys/             # PCI, Storage, Video DRM/KMS, USB, Net, Audio, Evdev
│   │   └── sys/                # Ring-3 .sys driver loader & 0x1000..0x100A driver syscalls
│   └── src/                    # Kernel C11 & x86_64 GAS assembly implementation
├── drivers/                    # 19 Modular Ring-3 `.sys` Hardware Drivers
│   ├── include/rotex_drv_sdk.h # Ring-3 .sys SDK + Linux `pci_driver` (`lkcompat`) header
│   ├── storage/                # ahci.sys, nvme.sys, ata_piix.sys, virtio_blk.sys
│   ├── video/                  # gop_drm.sys (UEFI GOP/VBE/Bochs KMS), virtio_gpu.sys
│   ├── usb/                    # xhci.sys, ehci.sys, uhci_ohci.sys, usb_hid.sys, usb_storage.sys
│   ├── net/                    # e1000.sys, rtl8169.sys, virtio_net.sys
│   ├── audio/                  # hda.sys (Intel HD Audio), ac97.sys
│   ├── input/                  # ps2.sys (i8042 Keyboard & Mouse -> evdev + TTY)
│   └── char/                   # rtc_cmos.sys, serial_16550.sys
├── user/init/                  # Ring-3 PID 1 bootstrap, interactive shell & Arch/Plasma launcher
├── tools/                      # Helper scripts (install-to-arch-disk.sh)
└── docs/                       # Architectural documentation
```

---

## Building & Booting with an Arch Linux Disk

### 1. Build Kernel, All 19 `.sys` Drivers, and `init`
```bash
./kernel/get-deps
make -j$(nproc) build
```

### 2. Build Bootable USB Flash Drive `.img` (BIOS + UEFI, Zero `sudo`/`mtools` Needed)
```bash
./tools/build-usb-img.sh              # Produces rotexos-usb.img (or: make usb-img)
sudo dd if=rotexos-usb.img of=/dev/sdX bs=4M status=progress oflag=sync
```

### 3. Build Bootable Limine ISO / Disk Image
```bash
make iso        # Produces rotexos.iso (BIOS + UEFI bootable)
make all-hdd    # Produces rotexos.hdd (GPT + BIOS/UEFI Limine)
```

### 4. Boot with an Arch Linux Root Disk (KDE Plasma 6 Wayland)
Attach any raw GPT or MBR disk image containing an **Ext4** Arch Linux installation (`base`, `plasma-desktop`, `kwin`, `wayland`, `pipewire`):
```bash
make run-arch ARCH_DISK=/path/to/archlinux.img
```
Or install RotexOS directly onto a mounted Arch Linux partition / USB drive for bare-metal boot (including Windows 7-era BIOS PCs):
```bash
sudo ./tools/install-to-arch-disk.sh /mnt/arch
```
