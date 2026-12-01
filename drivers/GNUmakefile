# RotexOS Ring-3 `.sys` Modular Hardware Driver Build System

CC      ?= cc

ifeq ($(filter clean distclean,$(MAKECMDGOALS)),)
    override _ENSURE_DEPS := $(shell \
        if [ ! -f ../kernel/.deps-obtained ] || \
           [ ! -f ../kernel/libpayload-usb/drivers/usb/xhci.c ] || \
           [ ! -f ../kernel/freestanding-c-hdrs/include/stdint.h ]; then \
            ../kernel/get-deps >&2; \
        fi)
endif

CFLAGS  := -O2 -pipe -Wall -Wextra -std=gnu11 -ffreestanding -fno-stack-protector \
           -fno-stack-check -fPIC -m64 -march=x86-64 -mno-red-zone -nostdlib -nostdinc \
           -isystem ../kernel/freestanding-c-hdrs/include -I include
LDFLAGS := -nostdlib -pie -Wl,-Bsymbolic -Wl,--build-id=none -Wl,-z,max-page-size=0x1000 \
           -Wl,-z,noexecstack -Wl,-T,sys_driver.lds

BIN_DIR := bin

SYS_TARGETS := \
    $(BIN_DIR)/ahci.sys \
    $(BIN_DIR)/nvme.sys \
    $(BIN_DIR)/ata_piix.sys \
    $(BIN_DIR)/virtio_blk.sys \
    $(BIN_DIR)/gop_drm.sys \
    $(BIN_DIR)/virtio_gpu.sys \
    $(BIN_DIR)/xhci.sys \
    $(BIN_DIR)/ehci.sys \
    $(BIN_DIR)/uhci_ohci.sys \
    $(BIN_DIR)/usb_hid.sys \
    $(BIN_DIR)/usb_storage.sys \
    $(BIN_DIR)/e1000.sys \
    $(BIN_DIR)/rtl8169.sys \
    $(BIN_DIR)/virtio_net.sys \
    $(BIN_DIR)/hda.sys \
    $(BIN_DIR)/ac97.sys \
    $(BIN_DIR)/ps2.sys \
    $(BIN_DIR)/i2c_hid.sys \
    $(BIN_DIR)/wn821n_wifi.sys \
    $(BIN_DIR)/rtc_cmos.sys \
    $(BIN_DIR)/serial_16550.sys

.PHONY: all clean
all: $(SYS_TARGETS)

$(BIN_DIR):
	mkdir -p $(BIN_DIR)

$(BIN_DIR)/ahci.sys: storage/ahci/ahci_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN_DIR)/nvme.sys: storage/nvme/nvme_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN_DIR)/ata_piix.sys: storage/ata_piix/ata_piix_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN_DIR)/virtio_blk.sys: storage/virtio_blk/virtio_blk_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN_DIR)/gop_drm.sys: video/gop_drm/gop_drm_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN_DIR)/virtio_gpu.sys: video/virtio_gpu/virtio_gpu_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

LP_USB_DIR := ../kernel/libpayload-usb
LP_USB_SRCS := \
    $(LP_USB_DIR)/drivers/usb/usbinit.c \
    $(LP_USB_DIR)/drivers/usb/usb.c \
    $(LP_USB_DIR)/drivers/usb/usb_dev.c \
    $(LP_USB_DIR)/drivers/usb/quirks.c \
    $(LP_USB_DIR)/drivers/usb/generic_hub.c \
    $(LP_USB_DIR)/drivers/usb/usbhub.c \
    $(LP_USB_DIR)/drivers/usb/usbhid.c \
    $(LP_USB_DIR)/drivers/usb/usbmsc.c \
    $(LP_USB_DIR)/drivers/usb/xhci.c \
    $(LP_USB_DIR)/drivers/usb/xhci_commands.c \
    $(LP_USB_DIR)/drivers/usb/xhci_debug.c \
    $(LP_USB_DIR)/drivers/usb/xhci_devconf.c \
    $(LP_USB_DIR)/drivers/usb/xhci_events.c \
    $(LP_USB_DIR)/drivers/usb/xhci_rh.c \
    $(LP_USB_DIR)/drivers/usb/ehci.c \
    $(LP_USB_DIR)/drivers/usb/ehci_rh.c \
    $(LP_USB_DIR)/drivers/usb/ohci.c \
    $(LP_USB_DIR)/drivers/usb/ohci_rh.c \
    $(LP_USB_DIR)/drivers/usb/uhci.c \
    $(LP_USB_DIR)/drivers/usb/uhci_rh.c

LP_USB_CFLAGS := -O2 -pipe -Wall -Wno-address-of-packed-member -std=gnu11 \
    -ffreestanding -fno-stack-protector -fno-stack-check -fPIC -m64 -march=x86-64 \
    -mno-red-zone -nostdlib -nostdinc \
    -include usb/lp_shim/libpayload-config.h \
    -include $(LP_USB_DIR)/commonlib/bsd/include/commonlib/bsd/compiler.h \
    -I usb/lp_shim \
    -I $(LP_USB_DIR)/include \
    -I $(LP_USB_DIR)/include/x86 \
    -I $(LP_USB_DIR)/commonlib/bsd/include \
    -I $(LP_USB_DIR)/drivers/usb

$(BIN_DIR)/xhci.sys: usb/xhci/xhci_sys.c $(LP_USB_SRCS) usb/lp_shim/libpayload-config.h usb/lp_shim/arch/virtual.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(LP_USB_CFLAGS) usb/xhci/xhci_sys.c $(LP_USB_SRCS) $(LDFLAGS) -o $@

$(BIN_DIR)/ehci.sys: usb/ehci/ehci_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN_DIR)/uhci_ohci.sys: usb/uhci_ohci/uhci_ohci_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN_DIR)/usb_hid.sys: usb/usb_hid/usb_hid_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN_DIR)/usb_storage.sys: usb/usb_storage/usb_storage_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN_DIR)/e1000.sys: net/e1000/e1000_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN_DIR)/rtl8169.sys: net/rtl8169/rtl8169_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN_DIR)/virtio_net.sys: net/virtio_net/virtio_net_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN_DIR)/hda.sys: audio/hda/hda_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN_DIR)/ac97.sys: audio/ac97/ac97_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN_DIR)/ps2.sys: input/ps2/ps2_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN_DIR)/i2c_hid.sys: input/i2c_hid/i2c_hid_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN_DIR)/wn821n_wifi.sys: net/wn821n_wifi/wn821n_wifi_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN_DIR)/rtc_cmos.sys: char/rtc_cmos/rtc_cmos_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BIN_DIR)/serial_16550.sys: char/serial_16550/serial_16550_sys.c include/rotex_drv_sdk.h sys_driver.lds | $(BIN_DIR)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

clean:
	rm -rf $(BIN_DIR)
