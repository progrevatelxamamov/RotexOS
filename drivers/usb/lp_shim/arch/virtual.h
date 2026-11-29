/*
 * RotexOS - Ring-3 Address Translation Override for `libpayload` USB Stack
 *
 * Replaces `libpayload/include/x86/arch/virtual.h` so `virt_to_phys()` and
 * `phys_to_virt()` dynamically translate Ring-3 DMA & MMIO apertures mapped
 * via `SYS_ROTEX_ALLOC_DMA` and `SYS_ROTEX_MAP_MMIO` (including 64-bit PCIe BARs!).
 */

#ifndef _ARCH_VIRTUAL_H
#define _ARCH_VIRTUAL_H

unsigned long lp_rotex_virt_to_phys(const volatile void *virt);
void         *lp_rotex_phys_to_virt(unsigned long phys);

#define virt_to_phys(virt)  lp_rotex_virt_to_phys((const volatile void *)(virt))
#define phys_to_virt(phys)  lp_rotex_phys_to_virt((unsigned long)(phys))

#define virt_to_bus(addr)   virt_to_phys(addr)
#define bus_to_virt(addr)   phys_to_virt(addr)

#endif /* _ARCH_VIRTUAL_H */
