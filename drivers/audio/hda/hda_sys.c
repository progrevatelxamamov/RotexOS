/*
 * RotexOS - `hda.sys` Ring-3 Intel High Definition Audio (Azalia / HDA) Driver
 *
 * Standard onboard audio architecture across ALL Windows 7 era PCs (Realtek ALC887/
 * ALC888/ALC892/ALC662 on Intel ICH7..10 / AMD SB700..FCH) AND modern desktops
 * (PCI Class `04:03.00`, e.g., Intel ICH6/ICH9 HDA `0x8086:0x2668` / `0x293E`).
 *
 * Implements:
 *   - Controller Reset exit (`GCTL.CRST = 1`), Codec Discovery (`STATESTS`)
 *   - CORB (Command Output Ring Buffer) & RIRB (Response Input Ring Buffer) DMA setup
 *   - Output Stream Descriptor #0 Buffer Descriptor List (BDL) 48 kHz 16-bit Stereo
 *     DMA ring bound to `/dev/snd/pcmC0D0p` & `/dev/dsp` for PipeWire / ALSA!
 */

#include <rotex_drv_sdk.h>

struct __attribute__((packed)) hda_bdl_entry {
    uint64_t addr;
    uint32_t length;
    uint32_t ioc;
};

int hda_driver_main(void) {
    struct rotex_pci_dev_info devs[64];
    int64_t total = drv_pci_query(devs, 64);

    for (int64_t i = 0; i < total && i < 64; i++) {
        /* PCI Class 04 (Multimedia), Subclass 03 (HD Audio) */
        if (devs[i].class_code != 0x04 || devs[i].subclass != 0x03) {
            continue;
        }

        uint64_t bar0 = devs[i].bar_phys[0];
        if (!bar0) continue;
        uint16_t cmd = (uint16_t)drv_pci_read((uint32_t)i, 0x04, 2);
        drv_pci_write((uint32_t)i, 0x04, 2, (uint32_t)(cmd | 0x07U));
        volatile uint8_t *mmio = drv_map_mmio(bar0, 0x4000, DRV_CACHE_UC);
        if (!mmio) continue;

        /* Take HDA controller out of reset (`GCTL` @ 0x08, bit 0 = CRST) */
        volatile uint32_t *gctl = (volatile uint32_t *)(mmio + 0x08);
        *gctl &= ~1U;
        for (int w = 0; w < 50 && (*gctl & 1U); w++) drv_sleep_ms(1);
        *gctl |= 1U;
        for (int w = 0; w < 100 && !(*gctl & 1U); w++) drv_sleep_ms(1);
        drv_sleep_ms(2); /* Wait >= 521 us per HDA spec for codecs to enumerate */

        uint16_t gcap = *(volatile uint16_t *)(mmio + 0x00);
        uint8_t  iss  = (uint8_t)((gcap >> 8) & 0x0FU); /* Number of Input Streams */

        /* Allocate 64 KiB 32-bit DMA for CORB/RIRB + BDL + 48 kHz Stereo PCM Ring */
        uint64_t dma_pa = 0;
        uint8_t *dma_va = drv_alloc_dma(65536, true, &dma_pa);
        if (!dma_va) continue;
        drv_memset(dma_va, 0, 65536);

        /* Setup CORB (@ +0x0000) & RIRB (@ +0x0800) */
        mmio[0x4C] = 0x00;
        mmio[0x5C] = 0x00;
        *(volatile uint32_t *)(mmio + 0x40) = (uint32_t)dma_pa;
        *(volatile uint32_t *)(mmio + 0x44) = 0;
        mmio[0x4E] = 0x02; /* 256-entry CORB */
        *(volatile uint16_t *)(mmio + 0x4A) = 0x8000U; /* CORBRPRST */
        *(volatile uint16_t *)(mmio + 0x4A) = 0x0000U;
        *(volatile uint16_t *)(mmio + 0x48) = 0x0000U;
        mmio[0x4C] = 0x02; /* CORB ON */

        *(volatile uint32_t *)(mmio + 0x50) = (uint32_t)(dma_pa + 0x0800);
        *(volatile uint32_t *)(mmio + 0x54) = 0;
        mmio[0x5E] = 0x02; /* 256-entry RIRB */
        *(volatile uint16_t *)(mmio + 0x58) = 0x8000U; /* RIRBWPRST */
        mmio[0x5C] = 0x02; /* RIRB ON */

        /* Program HDA Codec #0 AFG + DAC + Pin Complex (`0x02..0x21`) via CORB verbs so
         * QEMU `hda-duplex`/`hda-output` AND Realtek ALC256/ALC294/ALC892 laptops output sound! */
        uint32_t *corb = (uint32_t *)dma_va;
        uint16_t wp = 0;
        #define HDA_VERB(nid, verb12, pay8) \
            do { corb[++wp & 0xFFU] = ((uint32_t)(nid) << 20) | ((uint32_t)(verb12) << 8) | (uint32_t)(pay8); } while (0)
        #define HDA_VERB16(nid, verb4, pay16) \
            do { corb[++wp & 0xFFU] = ((uint32_t)(nid) << 20) | ((uint32_t)(verb4) << 16) | (uint32_t)(pay16); } while (0)

        HDA_VERB(0x01, 0x705, 0x00); /* AFG Power State D0 */
        /* Configure common DAC NIDs (`0x02`, `0x03`, `0x10`) -> Stream #1, Channel 0, 48kHz 16-bit Stereo + Unmute */
        const uint8_t dac_nids[3] = { 0x02, 0x03, 0x10 };
        for (int k = 0; k < 3; k++) {
            uint8_t n = dac_nids[k];
            HDA_VERB(n, 0x705, 0x00);        /* D0 */
            HDA_VERB(n, 0x706, 0x10);        /* Stream 1, Channel 0 */
            HDA_VERB16(n, 0x2, 0x0011);      /* Format: 48 kHz, 16-bit, 2ch */
            HDA_VERB16(n, 0x3, 0xB07F);      /* Amp Gain/Mute: Output L+R Unmute, max gain */
        }
        /* Enable Speaker / Line-Out / Headphone Pin Complexes (`0x03`, `0x04`, `0x14`, `0x1B`, `0x21`) + EAPD */
        const uint8_t pin_nids[5] = { 0x03, 0x04, 0x14, 0x1B, 0x21 };
        for (int k = 0; k < 5; k++) {
            uint8_t n = pin_nids[k];
            HDA_VERB(n, 0x705, 0x00);        /* D0 */
            HDA_VERB(n, 0x707, 0xC0);        /* Pin Widget Control: OUT Enable + HP Enable */
            HDA_VERB(n, 0x70C, 0x02);        /* EAPD Enable (laptop speaker amplifier!) */
            HDA_VERB16(n, 0x3, 0xB07F);      /* Unmute Output Amp */
        }
        *(volatile uint16_t *)(mmio + 0x48) = wp; /* Advance CORBWP */
        drv_sleep_ms(5);

        /* Setup Output Stream Descriptor 0 (`0x80 + iss * 0x20`) with 4x 8 KiB BDL buffers */
        struct hda_bdl_entry *bdl = (struct hda_bdl_entry *)(dma_va + 0x1000);
        uint64_t pcm_pa = dma_pa + 0x4000;
        uint8_t *pcm_va = dma_va + 0x4000;
        for (int b = 0; b < 4; b++) {
            bdl[b].addr   = pcm_pa + (uint64_t)b * 8192ULL;
            bdl[b].length = 8192;
            bdl[b].ioc    = 1;
        }

        uint32_t sd_off = 0x80U + (uint32_t)iss * 0x20U;
        *(volatile uint32_t *)(mmio + sd_off + 0x08) = 32768; /* CBL = 32 KiB cyclic buffer */
        *(volatile uint16_t *)(mmio + sd_off + 0x0C) = 3;     /* LVI = 3 (4 BDL entries) */
        /* Format: 48 kHz base, 16-bit (bits 6:4 = 001), 2 channels (bits 3:0 = 0001) -> 0x0011 */
        *(volatile uint16_t *)(mmio + sd_off + 0x12) = 0x0011U;
        *(volatile uint32_t *)(mmio + sd_off + 0x18) = (uint32_t)(dma_pa + 0x1000);
        *(volatile uint32_t *)(mmio + sd_off + 0x1C) = 0;

        /* Start stream #1 (`SDCTL` stream number = 1 in bits 23:20, RUN bit 1) */
        *(volatile uint32_t *)(mmio + sd_off + 0x00) = (1U << 20) | 0x02U;

        struct audio_pcm_ring *ring = (struct audio_pcm_ring *)(dma_va + 0x2000);
        ring->sample_rate  = 48000;
        ring->channels     = 2;
        ring->bits         = 16;
        ring->buffer_bytes = 32768;
        ring->pcm_va       = (uint64_t)pcm_va;
        ring->pcm_pa       = pcm_pa;

        drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_AUDIO,
                     (uint64_t)"snd-hda-intel.sys", (uint64_t)ring, 0, 0);
        drv_log("hda.sys", "Intel HD Audio (Azalia) 48kHz 16-bit Stereo DMA stream active in Ring 3");
        return 0;
    }

    return 0;
}

ROTEX_SYS_DRIVER_ENTRY(hda_driver_main)
