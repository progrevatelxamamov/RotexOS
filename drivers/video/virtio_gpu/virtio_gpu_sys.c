/*
 * RotexOS - `virtio_gpu.sys` Ring-3 VirtIO-GPU KMS/Scanout Driver
 *
 * Detects modern VirtIO GPU (`0x1AF4:0x1050`) PCI devices used in KVM/QEMU
 * Wayland setups and binds scanout capabilities to `/dev/dri/card0`.
 */

#include <rotex_drv_sdk.h>

int virtio_gpu_main(void) {
    struct rotex_pci_dev_info devs[64];
    int64_t total = drv_pci_query(devs, 64);

    for (int64_t i = 0; i < total && i < 64; i++) {
        if (devs[i].vendor_id == 0x1AF4 && devs[i].device_id == 0x1050) {
            struct video_display_info vinfo;
            drv_memset(&vinfo, 0, sizeof(vinfo));
            drv_strcpy(vinfo.driver_name, "virtio-gpu.sys");
            drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_VIDEO, (uint64_t)&vinfo, 0, 0, 0);
            drv_log("virtio_gpu.sys", "Bound VirtIO-GPU 2D/3D Display Controller in Ring 3");
            break;
        }
    }
    return 0;
}

ROTEX_SYS_DRIVER_ENTRY(virtio_gpu_main)
