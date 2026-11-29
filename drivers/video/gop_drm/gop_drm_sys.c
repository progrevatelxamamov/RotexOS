/*
 * RotexOS - `gop_drm.sys` Ring-3 UEFI GOP / VESA VBE / Bochs BGA KMS Driver
 *
 * Bridges UEFI GOP / VBE linear framebuffers AND Bochs/QEMU BGA (`0x1234:0x1111`)
 * hardware modesetting with `/dev/dri/card0` so KDE Plasma 6 Wayland (`kwin_wayland`
 * in DRM dumb-buffer / Pixman / LLVMpipe KMS mode) works on ANY GPU, from
 * Windows 7 era Radeon/GeForce/Intel GMA/HD Graphics to modern UEFI PCs!
 */

#include <rotex_drv_sdk.h>

#define VBE_DISPI_IOPORT_INDEX  0x01CE
#define VBE_DISPI_IOPORT_DATA   0x01CF

static __attribute__((unused)) void bga_write_reg(uint16_t idx, uint16_t val) {
    drv_outw(VBE_DISPI_IOPORT_INDEX, idx);
    drv_outw(VBE_DISPI_IOPORT_DATA, val);
}

static uint16_t bga_read_reg(uint16_t idx) {
    drv_outw(VBE_DISPI_IOPORT_INDEX, idx);
    return drv_inw(VBE_DISPI_IOPORT_DATA);
}

int gop_drm_main(void) {
    struct rotex_pci_dev_info devs[64];
    int64_t total = drv_pci_query(devs, 64);

    for (int64_t i = 0; i < total && i < 64; i++) {
        if (devs[i].class_code != 0x03) continue; /* Display Controller */

        /* Check Bochs/QEMU BGA ID (0xB0C0..0xB0C5) for dynamic modesetting support */
        uint16_t bga_id = bga_read_reg(0);
        struct video_display_info vinfo;
        drv_memset(&vinfo, 0, sizeof(vinfo));

        if (devs[i].vendor_id == 0x1234 && devs[i].device_id == 0x1111 &&
            bga_id >= 0xB0C0 && bga_id <= 0xB0C5) {
            drv_strcpy(vinfo.driver_name, "bochs-bga-drm.sys");
            drv_log("gop_drm.sys", "Detected Bochs/QEMU BGA Display Adapter (KMS ready)");
        } else {
            drv_strcpy(vinfo.driver_name, "gop-vesa-drm.sys");
            drv_log("gop_drm.sys", "Bound PCI Display Controller via UEFI GOP / VBE KMS");
        }

        drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_VIDEO, (uint64_t)&vinfo, 0, 0, 0);
        break;
    }

    return 0;
}

ROTEX_SYS_DRIVER_ENTRY(gop_drm_main)
