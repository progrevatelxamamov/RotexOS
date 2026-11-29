#!/usr/bin/env python3
"""
RotexOS - Self-Contained GPT + FAT32 (BIOS & UEFI) Bootable USB Image Builder

Builds a raw flashable `.img` disk image without requiring `sgdisk`, `parted`,
`mtools`, `dosfstools`, `losetup`, or root privileges (`sudo`).

Layout produced:
  - LBA 0          : Hybrid Protective MBR (bootable flag + EFI System Partition)
  - LBA 1..33      : Primary GPT Header + 128-entry Partition Array (CRC32 verified)
  - LBA 2048..end  : Partition 1 (EFI System Partition `C12A7328-F81F-11D2-BA4B-00A0C93EC93B`)
                     Formatted as standard FAT32 (with LFN long filename entries!)
                     Populated with:
                       /EFI/BOOT/BOOTX64.EFI
                       /EFI/BOOT/BOOTIA32.EFI
                       /boot/kernel
                       /boot/limine/limine.conf
                       /boot/limine/limine-bios.sys
                       /System/Drivers/*.sys
                       /sbin/init
  - Last 33 LBAs   : Backup GPT Partition Array + Backup GPT Header
"""

import argparse
import datetime
import os
import struct
import sys
import uuid
import zlib

SECTOR_SIZE = 512


def align_up(val: int, align: int) -> int:
    return (val + align - 1) & ~(align - 1)


def lfn_checksum(short_name_11: bytes) -> int:
    chk = 0
    for b in short_name_11:
        chk = (((chk & 1) << 7) + (chk >> 1) + b) & 0xFF
    return chk


def make_short_name(name: str, used: set) -> bytes:
    upper = "".join(ch for ch in name.upper() if ch.isalnum() or ch in "_-")
    if "." in name and name not in (".", ".."):
        stem_raw, ext_raw = name.rsplit(".", 1)
        stem = "".join(ch for ch in stem_raw.upper() if ch.isalnum() or ch in "_-") or "FILE"
        ext = "".join(ch for ch in ext_raw.upper() if ch.isalnum() or ch in "_-")[:3]
    else:
        stem = upper or "DIR"
        ext = ""

    exact_ok = (
        name.upper() == name
        and len(name.split(".")) <= 2
        and len(stem) <= 8
        and len(ext) <= 3
        and all(ch.isalnum() or ch in "_-." for ch in name)
    )
    if exact_ok:
        cand = stem.ljust(8, " ") + ext.ljust(3, " ")
        if cand not in used:
            used.add(cand)
            return cand.encode("ascii")

    for idx in range(1, 10000):
        suffix = f"~{idx}"
        base = stem[: max(1, 8 - len(suffix))] + suffix
        cand = base.ljust(8, " ") + ext.ljust(3, " ")
        if cand not in used:
            used.add(cand)
            return cand.encode("ascii")

    raise RuntimeError(f"Unable to allocate 8.3 short name for {name}")


def encode_dir_entry_with_lfn(name: str, attr: int, first_cluster: int, size: int, used_short: set) -> bytes:
    now = datetime.datetime.now(datetime.timezone.utc)
    dos_date = ((max(1980, now.year) - 1980) << 9) | (now.month << 5) | now.day
    dos_time = (now.hour << 11) | (now.minute << 5) | (now.second // 2)

    short11 = make_short_name(name, used_short)
    chk = lfn_checksum(short11)

    # Encode UTF-16LE LFN chunks of 13 characters each in reverse order
    utf16_chars = [ord(c) for c in name] + [0x0000]
    while len(utf16_chars) % 13 != 0:
        utf16_chars.append(0xFFFF)

    num_lfn = len(utf16_chars) // 13
    entries = bytearray()

    for seq_idx in range(num_lfn, 0, -1):
        chunk = utf16_chars[(seq_idx - 1) * 13 : seq_idx * 13]
        ord_byte = seq_idx | (0x40 if seq_idx == num_lfn else 0x00)
        part1 = struct.pack("<5H", *chunk[0:5])
        part2 = struct.pack("<6H", *chunk[5:11])
        part3 = struct.pack("<2H", *chunk[11:13])
        lfn_ent = (
            struct.pack("<B", ord_byte)
            + part1
            + struct.pack("<BBB", 0x0F, 0x00, chk)
            + part2
            + struct.pack("<H", 0)
            + part3
        )
        assert len(lfn_ent) == 32
        entries.extend(lfn_ent)

    hi_clus = (first_cluster >> 16) & 0xFFFF
    lo_clus = first_cluster & 0xFFFF
    sfn_ent = struct.pack(
        "<11sBBBHHHHHHHL",
        short11,
        attr,
        0,
        0,
        dos_time,
        dos_date,
        dos_date,
        hi_clus,
        dos_time,
        dos_date,
        lo_clus,
        size if not (attr & 0x10) else 0,
    )
    entries.extend(sfn_ent)
    return bytes(entries)


def dot_entry(dot_name: bytes, cluster: int) -> bytes:
    hi_clus = (cluster >> 16) & 0xFFFF
    lo_clus = cluster & 0xFFFF
    return struct.pack(
        "<11sBBBHHHHHHHL",
        dot_name.ljust(11, b" "),
        0x10,
        0,
        0,
        0,
        (46 << 9) | (1 << 5) | 1,
        (46 << 9) | (1 << 5) | 1,
        hi_clus,
        0,
        (46 << 9) | (1 << 5) | 1,
        lo_clus,
        0,
    )


class Fat32Builder:
    def __init__(self, total_sectors: int, sectors_per_cluster: int = 8):
        self.total_sectors = total_sectors
        self.spc = sectors_per_cluster
        self.cluster_bytes = self.spc * SECTOR_SIZE
        self.reserved_sectors = 32
        self.num_fats = 2

        approx_clusters = total_sectors // self.spc
        self.fat_sectors = align_up((approx_clusters + 2) * 4, SECTOR_SIZE) // SECTOR_SIZE
        self.data_start_sector = self.reserved_sectors + self.num_fats * self.fat_sectors
        self.total_clusters = (self.total_sectors - self.data_start_sector) // self.spc
        if self.total_clusters < 65525:
            raise ValueError(
                f"Partition has {self.total_clusters} clusters (< 65525 minimum for FAT32); "
                "increase image size or decrease sectors_per_cluster."
            )

        self.fat = [0] * (self.total_clusters + 2)
        self.fat[0] = 0x0FFFFFF8
        self.fat[1] = 0x0FFFFFFF
        self.next_free_cluster = 2
        self.cluster_payloads: dict[int, bytes] = {}

    def alloc_chain(self, data: bytes) -> int:
        if len(data) == 0:
            data = b""
        n_clusters = max(1, align_up(len(data), self.cluster_bytes) // self.cluster_bytes)
        if self.next_free_cluster + n_clusters > self.total_clusters + 2:
            raise RuntimeError("FAT32 partition out of space; increase USB_SIZE_MB.")

        first = self.next_free_cluster
        for i in range(n_clusters):
            c = first + i
            chunk = data[i * self.cluster_bytes : (i + 1) * self.cluster_bytes]
            if len(chunk) < self.cluster_bytes:
                chunk = chunk + b"\x00" * (self.cluster_bytes - len(chunk))
            self.cluster_payloads[c] = chunk
            self.fat[c] = (c + 1) if (i + 1 < n_clusters) else 0x0FFFFFFF

        self.next_free_cluster += n_clusters
        return first

    def populate_tree(self, host_root: str) -> None:
        # Reserve cluster 2 for Root Directory
        root_cluster = 2
        self.next_free_cluster = 3

        def build_dir(host_dir: str, self_clus: int, parent_clus: int) -> bytes:
            raw = bytearray()
            if self_clus != root_cluster:
                raw.extend(dot_entry(b".", self_clus))
                raw.extend(dot_entry(b"..", 0 if parent_clus == root_cluster else parent_clus))
            else:
                # Volume Label entry in root directory
                raw.extend(
                    struct.pack(
                        "<11sBBBHHHHHHHL",
                        b"ROTEXOS_USB",
                        0x08,
                        0,
                        0,
                        0,
                        (46 << 9) | (1 << 5) | 1,
                        (46 << 9) | (1 << 5) | 1,
                        0,
                        0,
                        (46 << 9) | (1 << 5) | 1,
                        0,
                        0,
                    )
                )

            used_short: set[str] = set()
            for entry in sorted(os.listdir(host_dir)):
                full = os.path.join(host_dir, entry)
                if os.path.isdir(full):
                    # Reserve 1 cluster placeholder first, then fill recursively
                    sub_clus = self.next_free_cluster
                    self.next_free_cluster += 1
                    sub_bytes = build_dir(full, sub_clus, self_clus)
                    self._store_at_reserved_or_chain(sub_clus, sub_bytes)
                    raw.extend(encode_dir_entry_with_lfn(entry, 0x10, sub_clus, 0, used_short))
                elif os.path.isfile(full):
                    with open(full, "rb") as f:
                        fdata = f.read()
                    f_clus = self.alloc_chain(fdata) if len(fdata) > 0 else 0
                    raw.extend(encode_dir_entry_with_lfn(entry, 0x20, f_clus, len(fdata), used_short))

            return bytes(raw)

        root_bytes = build_dir(host_root, root_cluster, root_cluster)
        self._store_at_reserved_or_chain(root_cluster, root_bytes)

    def _store_at_reserved_or_chain(self, first_clus: int, data: bytes) -> None:
        first_chunk = data[: self.cluster_bytes]
        if len(first_chunk) < self.cluster_bytes:
            first_chunk += b"\x00" * (self.cluster_bytes - len(first_chunk))
        self.cluster_payloads[first_clus] = first_chunk

        rem = data[self.cluster_bytes :]
        if not rem:
            self.fat[first_clus] = 0x0FFFFFFF
        else:
            tail = self.alloc_chain(rem)
            self.fat[first_clus] = tail

    def write_into(self, f, part_offset_bytes: int) -> None:
        # 1. Boot Sector (BPB + FAT32 Extended BPB) at sector 0 and backup at sector 6
        bpb = bytearray(SECTOR_SIZE)
        bpb[0:3] = b"\xEB\x58\x90"
        bpb[3:11] = b"MSWIN4.1"
        struct.pack_into("<H", bpb, 11, SECTOR_SIZE)
        struct.pack_into("<B", bpb, 13, self.spc)
        struct.pack_into("<H", bpb, 14, self.reserved_sectors)
        struct.pack_into("<B", bpb, 16, self.num_fats)
        struct.pack_into("<H", bpb, 17, 0)
        struct.pack_into("<H", bpb, 19, 0)
        struct.pack_into("<B", bpb, 21, 0xF8)
        struct.pack_into("<H", bpb, 22, 0)
        struct.pack_into("<H", bpb, 24, 32)
        struct.pack_into("<H", bpb, 26, 64)
        struct.pack_into("<I", bpb, 28, part_offset_bytes // SECTOR_SIZE)
        struct.pack_into("<I", bpb, 32, self.total_sectors)
        struct.pack_into("<I", bpb, 36, self.fat_sectors)
        struct.pack_into("<H", bpb, 40, 0)
        struct.pack_into("<H", bpb, 42, 0)
        struct.pack_into("<I", bpb, 44, 2)  # Root cluster = 2
        struct.pack_into("<H", bpb, 48, 1)  # FSInfo sector = 1
        struct.pack_into("<H", bpb, 50, 6)  # Backup boot sector = 6
        bpb[64] = 0x80
        bpb[66] = 0x29
        struct.pack_into("<I", bpb, 67, 0x20261129)
        bpb[71:82] = b"ROTEXOS_USB"
        bpb[82:90] = b"FAT32   "
        bpb[510:512] = b"\x55\xAA"

        # 2. FSInfo Sector (sector 1 & 7)
        fsinfo = bytearray(SECTOR_SIZE)
        struct.pack_into("<I", fsinfo, 0, 0x41615252)
        struct.pack_into("<I", fsinfo, 484, 0x61417272)
        free_cnt = (self.total_clusters + 2) - self.next_free_cluster
        struct.pack_into("<I", fsinfo, 488, free_cnt)
        struct.pack_into("<I", fsinfo, 492, self.next_free_cluster)
        fsinfo[510:512] = b"\x55\xAA"

        f.seek(part_offset_bytes)
        f.write(bpb)
        f.write(fsinfo)
        f.seek(part_offset_bytes + 6 * SECTOR_SIZE)
        f.write(bpb)
        f.write(fsinfo)

        # 3. Write FAT #1 & FAT #2
        fat_bytes = bytearray(self.fat_sectors * SECTOR_SIZE)
        for idx, val in enumerate(self.fat):
            struct.pack_into("<I", fat_bytes, idx * 4, val)

        for fat_i in range(self.num_fats):
            f.seek(part_offset_bytes + (self.reserved_sectors + fat_i * self.fat_sectors) * SECTOR_SIZE)
            f.write(fat_bytes)

        # 4. Write allocated data clusters
        for clus, payload in self.cluster_payloads.items():
            clus_sec = self.data_start_sector + (clus - 2) * self.spc
            f.seek(part_offset_bytes + clus_sec * SECTOR_SIZE)
            f.write(payload)


def write_gpt_and_pmbr(f, total_lbas: int, part_start_lba: int, part_end_lba: int) -> None:
    # Partition 1: BIOS Boot Partition (`ef02` -> 21686148-6449-6E6F-744E-656564454649)
    #   LBA 34..2047 (~1 MiB) — required by `limine bios-install` on GPT disks!
    # Partition 2: EFI System Partition (`ef00` -> C12A7328-F81F-11D2-BA4B-00A0C93EC93B)
    #   LBA 2048..part_end_lba — FAT32 volume holding UEFI BOOTX64.EFI + Limine + Kernel + .sys
    bios_boot_guid = uuid.UUID("21686148-6449-6E6F-744E-656564454649").bytes_le
    esp_type_guid = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B").bytes_le
    part1_guid = uuid.uuid5(uuid.NAMESPACE_DNS, "rotexos.usb.biosboot.part1").bytes_le
    part2_guid = uuid.uuid5(uuid.NAMESPACE_DNS, "rotexos.usb.esp.part2").bytes_le
    disk_guid = uuid.uuid5(uuid.NAMESPACE_DNS, "rotexos.usb.gpt.disk").bytes_le

    # 128 GPT partition entries (128 bytes each = 16,384 bytes = 32 sectors)
    entries = bytearray(128 * 128)
    bios_name = "BIOS Boot Partition".encode("utf-16le")[:72].ljust(72, b"\x00")
    esp_name = "RotexOS EFI & Boot".encode("utf-16le")[:72].ljust(72, b"\x00")

    struct.pack_into(
        "<16s16sQQQ72s",
        entries,
        0,
        bios_boot_guid,
        part1_guid,
        34,
        part_start_lba - 1,
        0x04,
        bios_name,
    )
    struct.pack_into(
        "<16s16sQQQ72s",
        entries,
        128,
        esp_type_guid,
        part2_guid,
        part_start_lba,
        part_end_lba,
        0x04,
        esp_name,
    )
    entries_crc = zlib.crc32(entries) & 0xFFFFFFFF

    def build_gpt_hdr(my_lba: int, alt_lba: int, part_arr_lba: int) -> bytes:
        hdr = bytearray(92)
        struct.pack_into(
            "<8sIIIIQQQQ16sQIII",
            hdr,
            0,
            b"EFI PART",
            0x00010000,
            92,
            0,
            0,
            my_lba,
            alt_lba,
            34,
            total_lbas - 34,
            disk_guid,
            part_arr_lba,
            128,
            128,
            entries_crc,
        )
        hdr_crc = zlib.crc32(hdr) & 0xFFFFFFFF
        struct.pack_into("<I", hdr, 16, hdr_crc)
        return bytes(hdr).ljust(SECTOR_SIZE, b"\x00")

    primary_hdr = build_gpt_hdr(1, total_lbas - 1, 2)
    backup_hdr = build_gpt_hdr(total_lbas - 1, 1, total_lbas - 33)

    # Protective MBR at LBA 0
    pmbr = bytearray(SECTOR_SIZE)
    pmbr_sectors = min(0xFFFFFFFF, total_lbas - 1)
    # Partition 1 entry @ offset 446: type 0xEE (GPT Protective)
    struct.pack_into(
        "<BBBBBBBBII",
        pmbr,
        446,
        0x00,
        0x00,
        0x02,
        0x00,
        0xEE,
        0xFF,
        0xFF,
        0xFF,
        1,
        pmbr_sectors,
    )
    pmbr[510:512] = b"\x55\xAA"

    f.seek(0)
    f.write(pmbr)
    f.seek(1 * SECTOR_SIZE)
    f.write(primary_hdr)
    f.write(entries)

    f.seek((total_lbas - 33) * SECTOR_SIZE)
    f.write(entries)
    f.write(backup_hdr)


def main() -> int:
    parser = argparse.ArgumentParser(description="Build RotexOS bootable USB .img")
    parser.add_argument("--staging", required=True, help="Staging directory containing root of USB FAT32 ESP")
    parser.add_argument("--output", required=True, help="Output .img file path")
    parser.add_argument("--size-mb", type=int, default=64, help="USB image size in MiB (default: 64)")
    args = parser.parse_args()

    if args.size_mb < 40:
        print("Error: --size-mb must be at least 40 MiB for standard FAT32 (>= 65525 clusters at 512B/cluster).", file=sys.stderr)
        return 1

    total_bytes = args.size_mb * 1024 * 1024
    total_lbas = total_bytes // SECTOR_SIZE
    part_start_lba = 2048  # 1 MiB aligned
    part_end_lba = total_lbas - 34
    part_sectors = part_end_lba - part_start_lba + 1

    # Choose sectors-per-cluster so FAT32 always has >= 65525 clusters even on compact 64 MiB images
    spc = 1
    if part_sectors // 8 >= 66000:
        spc = 8
    elif part_sectors // 4 >= 66000:
        spc = 4
    elif part_sectors // 2 >= 66000:
        spc = 2

    fat = Fat32Builder(total_sectors=part_sectors, sectors_per_cluster=spc)
    fat.populate_tree(args.staging)

    with open(args.output, "wb") as f:
        f.truncate(total_bytes)
        write_gpt_and_pmbr(f, total_lbas, part_start_lba, part_end_lba)
        fat.write_into(f, part_start_lba * SECTOR_SIZE)

    print(
        f"[mkusb_img] Created GPT+FAT32 image '{args.output}' "
        f"({args.size_mb} MiB, {fat.total_clusters} FAT32 clusters, spc={spc})"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
