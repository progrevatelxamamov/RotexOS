/*
 * RotexOS - `virtio_net.sys` Ring-3 VirtIO Network Interface Driver
 */

#include <rotex_drv_sdk.h>

int virtio_net_main(void) {
    struct rotex_pci_dev_info devs[64];
    int64_t total = drv_pci_query(devs, 64);

    for (int64_t i = 0; i < total && i < 64; i++) {
        if (devs[i].vendor_id == 0x1AF4 && devs[i].device_id == 0x1000) {
            uint16_t io = (uint16_t)devs[i].bar_phys[0];
            struct net_nic_registration reg;
            drv_memset(&reg, 0, sizeof(reg));
            drv_strcpy(reg.name, "eth0");
            reg.mtu = 1500;
            if (devs[i].bar_flags[0] & 1U) {
                for (int m = 0; m < 6; m++) reg.mac[m] = drv_inb(io + 0x14 + m);
            }
            drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_NET, (uint64_t)&reg, 0, 0, 0);
            drv_log("virtio_net.sys", "VirtIO-Net Ethernet adapter registered in Ring 3");
            break;
        }
    }
    return 0;
}

ROTEX_SYS_DRIVER_ENTRY(virtio_net_main)
