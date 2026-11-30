#!/usr/bin/env bash
# ==============================================================================
# RotexOS - Bootable USB Flash Drive Image Builder (`rotexos-usb.img`)
# ==============================================================================
# Builds a ready-to-flash hybrid Legacy BIOS (Windows 7 era PCs) + 64-bit/32-bit
# UEFI GPT+FAT32 `.img` image containing:
#   - Limine BIOS & UEFI bootloaders (`BOOTX64.EFI`, `BOOTIA32.EFI`, `limine-bios.sys`)
#   - RotexOS Ring-0 Kernel + Built-in uACPI (`boot/kernel`)
#   - All 19 Modular Ring-3 `.sys` Hardware Drivers (`System/Drivers/*.sys`)
#   - Fallback / Arch Linux & KDE Plasma 6 Handoff PID 1 (`sbin/init`)
#
# Flash directly to a USB stick on Linux/macOS:
#   sudo dd if=rotexos-usb.img of=/dev/sdX bs=4M status=progress oflag=sync
# Or on Windows using Rufus (DD mode) / Win32DiskImager / balenaEtcher.
# ==============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
cd "$REPO_ROOT"

OUTPUT_IMG="${1:-rotexos-usb.img}"
USB_SIZE_MB="${2:-${USB_SIZE_MB:-64}}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"

echo "==> [1/4] Building RotexOS kernel, 19 Ring-3 .sys drivers, and PID 1 init..."
if [[ ! -f kernel/.deps-obtained || \
      ! -f kernel/lwext4/include/ext4.h || \
      ! -f kernel/lwip/src/include/lwip/init.h || \
      ! -f kernel/fatfs/include/ff.h || \
      ! -f kernel/libpayload-usb/drivers/usb/xhci.c ]]; then
    ./kernel/get-deps
fi
make -j"$JOBS" build

echo "==> [2/4] Preparing Limine BIOS + UEFI bootloader binaries..."
if [[ ! -x limine-binary/limine ]]; then
    rm -rf limine-binary
    git clone --branch=v11.x-binary --depth=1 \
        https://github.com/Limine-Bootloader/Limine.git limine-binary
    rm -rf limine-binary/.git
    make -C limine-binary CC="${HOST_CC:-cc}" CFLAGS="-O2 -pipe"
fi

echo "==> [3/4] Staging USB filesystem layout (BIOS + UEFI + .sys modules)..."
STAGING_DIR="$(mktemp -d "${TMPDIR:-/tmp}/rotexos-usb-stage.XXXXXX")"
trap 'rm -rf "$STAGING_DIR"' EXIT

mkdir -p \
    "$STAGING_DIR/EFI/BOOT" \
    "$STAGING_DIR/boot/limine" \
    "$STAGING_DIR/System/Drivers" \
    "$STAGING_DIR/lib/modules" \
    "$STAGING_DIR/sbin"

cp kernel/bin/kernel "$STAGING_DIR/boot/kernel"
python3 "$REPO_ROOT/tools/build_initramfs.py" "$STAGING_DIR/boot/initramfs.tar"
cp drivers/bin/*.sys "$STAGING_DIR/System/Drivers/"
cp drivers/bin/*.sys "$STAGING_DIR/lib/modules/"
cp user/init/bin/init "$STAGING_DIR/sbin/init"
cp limine.conf "$STAGING_DIR/boot/limine/limine.conf"
cp limine-binary/limine-bios.sys "$STAGING_DIR/boot/limine/limine-bios.sys"
cp limine-binary/BOOTX64.EFI "$STAGING_DIR/EFI/BOOT/BOOTX64.EFI"
if [[ -f limine-binary/BOOTIA32.EFI ]]; then
    cp limine-binary/BOOTIA32.EFI "$STAGING_DIR/EFI/BOOT/BOOTIA32.EFI"
fi

echo "==> [4/4] Generating GPT + FAT32 USB disk image ($OUTPUT_IMG, ${USB_SIZE_MB} MiB)..."
python3 "$REPO_ROOT/tools/mkusb_img.py" \
    --staging "$STAGING_DIR" \
    --output "$OUTPUT_IMG" \
    --size-mb "$USB_SIZE_MB"

echo "==> Installing Limine Legacy BIOS bootcode into MBR/GPT gap (Win7-era BIOS support)..."
./limine-binary/limine bios-install "$OUTPUT_IMG"

echo ""
echo "======================================================================"
echo "  SUCCESS: Bootable USB Flash Image Ready -> $OUTPUT_IMG"
echo "  Size:    $(du -h "$OUTPUT_IMG" | awk '{print $1}') (${USB_SIZE_MB} MiB logical)"
echo "  Modes:   64-bit UEFI, 32-bit UEFI, and Legacy BIOS (Win7-era PCs)"
echo ""
echo "  Write to USB flash drive:"
echo "    sudo dd if=$OUTPUT_IMG of=/dev/sdX bs=4M status=progress oflag=sync"
echo "======================================================================"
