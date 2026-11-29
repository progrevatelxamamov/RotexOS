#!/usr/bin/env bash
# RotexOS Helper Script: Install RotexOS Kernel + 19 Ring-3 `.sys` Drivers onto
# an existing Arch Linux disk/partition so Limine boots Arch Linux + KDE Plasma 6!
set -euo pipefail

MOUNT_DIR="${1:-}"
if [[ -z "$MOUNT_DIR" || ! -d "$MOUNT_DIR" ]]; then
    echo "Usage: $0 <mounted-arch-linux-root-or-esp>"
    exit 1
fi

echo "[RotexOS] Building kernel, 19 Ring-3 .sys drivers, and fallback init..."
make -j"$(nproc)" build

echo "[RotexOS] Installing kernel & Ring-3 .sys modules into $MOUNT_DIR..."
install -d "$MOUNT_DIR/boot" "$MOUNT_DIR/boot/limine" "$MOUNT_DIR/System/Drivers" "$MOUNT_DIR/lib/modules"
install -m 0755 kernel/bin/kernel "$MOUNT_DIR/boot/kernel"
install -m 0755 drivers/bin/*.sys "$MOUNT_DIR/System/Drivers/"
install -m 0755 drivers/bin/*.sys "$MOUNT_DIR/lib/modules/"
install -m 0644 limine.conf "$MOUNT_DIR/boot/limine/limine.conf"

echo "[RotexOS] Done! Install Limine onto your boot drive and select 'RotexOS (Arch Linux Root + KDE Plasma 6 Wayland)'."
