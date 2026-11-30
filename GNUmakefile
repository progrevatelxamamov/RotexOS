# RotexOS Top-Level Build System (Kernel + 19 Ring-3 `.sys` Drivers + PID 1 `init` + Limine ISO/HDD)

.SUFFIXES:
.DELETE_ON_ERROR:

QEMUFLAGS := -m 2G -smp 4 -serial stdio -device qemu-xhci,id=xhci0 -device usb-kbd,bus=xhci0.0 -device intel-hda -device hda-duplex -netdev user,id=n0 -device e1000,netdev=n0

override QEMU_MACHINE_FLAGS := -M q35
override QEMU_UEFI_FLAGS := \
    -drive if=pflash,unit=0,format=raw,file=edk2-ovmf-bins/ovmf-code-x86_64.fd,readonly=on

override IMAGE_NAME := rotexos

HDD_SIZE := 128

override HDD_HEADS := 64
override HDD_SECTORS_PER_TRACK := 32
override HDD_CYLINDER_SECTORS := $(shell echo $$(( $(HDD_HEADS) * $(HDD_SECTORS_PER_TRACK) )))
override HDD_PART_START := $(HDD_CYLINDER_SECTORS)
override HDD_PART_SECTORS := $(shell echo $$(( ($(HDD_SIZE) - 2) * $(HDD_CYLINDER_SECTORS) )))
override HDD_PART_END := $(shell echo $$(( $(HDD_PART_START) + $(HDD_PART_SECTORS) - 1 )))
override HDD_PART_OFFSET := $(shell echo $$(( $(HDD_PART_START) * 512 )))

HOST_CC := cc
HOST_CFLAGS := -g -O2 -pipe
HOST_CPPFLAGS :=
HOST_LDFLAGS :=
HOST_LIBS :=

.PHONY: all build kernel drivers user-init iso usb-img all-hdd
all: build

# Build all OS binaries (Kernel + 19 Ring-3 `.sys` Drivers + Ring-3 `init`) without requiring xorriso
build: kernel drivers user-init

iso: $(IMAGE_NAME).iso

# Build bootable BIOS + UEFI USB flash drive `.img` (`rotexos-usb.img`) without root/mtools/sgdisk
usb-img: $(IMAGE_NAME)-usb.img

$(IMAGE_NAME)-usb.img: kernel drivers user-init tools/build_initramfs.py limine.conf
	./tools/build-usb-img.sh $@

all-hdd: $(IMAGE_NAME).hdd

.PHONY: run run-uefi run-arch
run: $(IMAGE_NAME).iso
	qemu-system-x86_64 \
		$(QEMU_MACHINE_FLAGS) \
		-cdrom $(IMAGE_NAME).iso \
		-boot d \
		$(QEMUFLAGS)

run-uefi: edk2-ovmf-bins $(IMAGE_NAME).iso
	qemu-system-x86_64 \
		$(QEMU_MACHINE_FLAGS) \
		$(QEMU_UEFI_FLAGS) \
		-cdrom $(IMAGE_NAME).iso \
		-boot d \
		$(QEMUFLAGS)

# Boot RotexOS attached to an Arch Linux Ext4 root disk (`ARCH_DISK=archlinux.img`)
ARCH_DISK ?= archlinux.img
run-arch: $(IMAGE_NAME).iso
	qemu-system-x86_64 \
		$(QEMU_MACHINE_FLAGS) \
		-cdrom $(IMAGE_NAME).iso \
		-drive id=archroot,file=$(ARCH_DISK),format=raw,if=none \
		-device ahci,id=ahci0 \
		-device ide-hd,drive=archroot,bus=ahci0.0 \
		-boot d \
		$(QEMUFLAGS)

.INTERMEDIATE: edk2-ovmf-bins.tar.gz
edk2-ovmf-bins.tar.gz:
	curl -fL -o $@ https://github.com/osdev0/edk2-ovmf-stable-bins/releases/latest/download/edk2-ovmf-bins.tar.gz

edk2-ovmf-bins: edk2-ovmf-bins.tar.gz
	rm -rf edk2-ovmf-bins
	gunzip < edk2-ovmf-bins.tar.gz | tar -xf -

limine-binary/limine:
	rm -rf limine-binary
	git clone --branch=v11.x-binary --depth=1 https://github.com/Limine-Bootloader/Limine.git limine-binary
	rm -rf limine-binary/.git
	$(MAKE) -C limine-binary \
		CC="$(HOST_CC)" \
		CFLAGS="$(HOST_CFLAGS)" \
		CPPFLAGS="$(HOST_CPPFLAGS)" \
		LDFLAGS="$(HOST_LDFLAGS)" \
		LIBS="$(HOST_LIBS)"

kernel/.deps-obtained: kernel/get-deps
	./kernel/get-deps

.PHONY: ensure-deps
ensure-deps:
	@if [ ! -f kernel/.deps-obtained ] || \
	    [ ! -f kernel/lwext4/include/ext4.h ] || \
	    [ ! -f kernel/lwip/src/include/lwip/init.h ] || \
	    [ ! -f kernel/fatfs/include/ff.h ] || \
	    [ ! -f kernel/libpayload-usb/drivers/usb/xhci.c ]; then \
	    ./kernel/get-deps; \
	fi

kernel: ensure-deps
	$(MAKE) -C kernel

drivers: ensure-deps
	$(MAKE) -C drivers

user-init: ensure-deps
	$(MAKE) -C user/init

initramfs.tar: tools/build_initramfs.py
	python3 tools/build_initramfs.py $@

$(IMAGE_NAME).iso: limine-binary/limine kernel drivers user-init initramfs.tar
	rm -rf iso_root
	mkdir -p iso_root/boot iso_root/boot/limine iso_root/System/Drivers iso_root/sbin iso_root/EFI/BOOT
	cp -v kernel/bin/kernel iso_root/boot/
	cp -v initramfs.tar iso_root/boot/initramfs.tar
	cp -v drivers/bin/*.sys iso_root/System/Drivers/
	cp -v user/init/bin/init iso_root/sbin/init
	cp -v limine.conf limine-binary/limine-bios.sys limine-binary/limine-bios-cd.bin limine-binary/limine-uefi-cd.bin iso_root/boot/limine/
	cp -v limine-binary/BOOTX64.EFI iso_root/EFI/BOOT/
	cp -v limine-binary/BOOTIA32.EFI iso_root/EFI/BOOT/
	xorriso -as mkisofs -R -r -J -b boot/limine/limine-bios-cd.bin \
		-no-emul-boot -boot-load-size 4 -boot-info-table -hfsplus \
		-apm-block-size 2048 --efi-boot boot/limine/limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image --protective-msdos-label \
		iso_root -o $(IMAGE_NAME).iso
	./limine-binary/limine bios-install $(IMAGE_NAME).iso
	rm -rf iso_root

$(IMAGE_NAME).hdd: limine-binary/limine kernel drivers user-init initramfs.tar
	rm -f $(IMAGE_NAME).hdd
	dd if=/dev/zero bs=1024k count=0 seek=$(HDD_SIZE) of=$(IMAGE_NAME).hdd
	PATH=$$PATH:/usr/sbin:/sbin sgdisk $(IMAGE_NAME).hdd -n 1:$(HDD_PART_START):$(HDD_PART_END) -t 1:ef00 -m 1
	./limine-binary/limine bios-install $(IMAGE_NAME).hdd
	mformat -i $(IMAGE_NAME).hdd@@$(HDD_PART_OFFSET) -T $(HDD_PART_SECTORS) -h $(HDD_HEADS) -s $(HDD_SECTORS_PER_TRACK) ::
	mmd -i $(IMAGE_NAME).hdd@@$(HDD_PART_OFFSET) ::/EFI ::/EFI/BOOT ::/boot ::/boot/limine ::/System ::/System/Drivers ::/sbin
	mcopy -i $(IMAGE_NAME).hdd@@$(HDD_PART_OFFSET) kernel/bin/kernel ::/boot
	mcopy -i $(IMAGE_NAME).hdd@@$(HDD_PART_OFFSET) initramfs.tar ::/boot/initramfs.tar
	mcopy -i $(IMAGE_NAME).hdd@@$(HDD_PART_OFFSET) drivers/bin/*.sys ::/System/Drivers
	mcopy -i $(IMAGE_NAME).hdd@@$(HDD_PART_OFFSET) user/init/bin/init ::/sbin/init
	mcopy -i $(IMAGE_NAME).hdd@@$(HDD_PART_OFFSET) limine.conf limine-binary/limine-bios.sys ::/boot/limine
	mcopy -i $(IMAGE_NAME).hdd@@$(HDD_PART_OFFSET) limine-binary/BOOTX64.EFI ::/EFI/BOOT
	mcopy -i $(IMAGE_NAME).hdd@@$(HDD_PART_OFFSET) limine-binary/BOOTIA32.EFI ::/EFI/BOOT

.PHONY: clean
clean:
	$(MAKE) -C kernel clean
	$(MAKE) -C drivers clean
	$(MAKE) -C user/init clean
	rm -rf iso_root $(IMAGE_NAME).iso $(IMAGE_NAME).hdd initramfs.tar

.PHONY: distclean
distclean: clean
	$(MAKE) -C kernel distclean
	rm -rf limine-binary limine-binary.tar.gz edk2-ovmf-bins edk2-ovmf-bins.tar.gz
