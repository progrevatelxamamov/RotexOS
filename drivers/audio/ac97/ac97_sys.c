/*
 * RotexOS - `ac97.sys` Ring-3 Intel ICH AC'97 Legacy Audio Driver
 *
 * Supports older Windows XP / early Windows 7 PCs and virtual machines with
 * Intel 82801AA/AB/CA/DB AC'97 Audio (`0x8086:0x2415`, PCI Class `04:01.00`).
 */

#include <rotex_drv_sdk.h>

int ac97_driver_main(void) {
    struct rotex_pci_dev_info devs[64];
    int64_t total = drv_pci_query(devs, 64);

    for (int64_t i = 0; i < total && i < 64; i++) {
        if (devs[i].class_code != 0x04 || devs[i].subclass != 0x01) continue;
        if (!(devs[i].bar_flags[0] & 1U) || !(devs[i].bar_flags[1] & 1U)) continue;

        uint16_t nam_io  = (uint16_t)devs[i].bar_phys[0];
        uint16_t nabm_io = (uint16_t)devs[i].bar_phys[1];

        /* Cold reset + unmute Master & PCM Out */
        drv_outl(nabm_io + 0x2C, 0x02U);
        drv_outw(nam_io + 0x00, 0x0000U);
        drv_outw(nam_io + 0x02, 0x0000U); /* Master volume = 0 dB */
        drv_outw(nam_io + 0x18, 0x0808U); /* PCM Out volume */

        uint64_t dma_pa = 0;
        uint8_t *dma_va = drv_alloc_dma(40960, true, &dma_pa);
        if (!dma_va) continue;
        drv_memset(dma_va, 0, 40960);

        struct audio_pcm_ring *ring = (struct audio_pcm_ring *)dma_va;
        ring->sample_rate  = 48000;
        ring->channels     = 2;
        ring->bits         = 16;
        ring->buffer_bytes = 32768;
        ring->pcm_va       = (uint64_t)(dma_va + 4096);
        ring->pcm_pa       = dma_pa + 4096;

        drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_AUDIO,
                     (uint64_t)"snd-intel8x0-ac97.sys", (uint64_t)ring, 0, 0);
        drv_log("ac97.sys", "Intel AC'97 Audio Codec initialized in Ring 3");
        break;
    }
    return 0;
}

ROTEX_SYS_DRIVER_ENTRY(ac97_driver_main)
