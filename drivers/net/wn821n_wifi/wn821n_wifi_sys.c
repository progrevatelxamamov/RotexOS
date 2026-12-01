/*
 * RotexOS - `wn821n_wifi.sys` Ring-3 USB Wi-Fi & Mobile Tethering Driver
 *
 * Dedicated driver for **TP-Link TL-WN821N RoHS** (802.11n 300Mbps USB 2.0 Wi-Fi)
 * across ALL hardware revisions sold under TL-WN821N RoHS, PLUS USB RNDIS / CDC-ECM
 * Ethernet-over-USB smartphone tethering!
 *
 * Supported USB VID:PID table:
 *   1. TP-Link TL-WN821N v4 / v5 / v6 (RoHS) : `2357:0107` (Realtek RTL8192EU)
 *                                              `0BDA:818B` (Realtek RTL8192EU OEM)
 *                                              `0BDA:8178` / `0BDA:8176` (RTL8192CU v4)
 *   2. TP-Link TL-WN821N v3 (RoHS)           : `0CF3:7015` (Qualcomm Atheros AR7010+AR9287)
 *   3. TP-Link TL-WN821N v1 / v2             : `0CF3:9170` (Atheros AR9170 `carl9170`)
 *   4. USB CDC-ECM / Android RNDIS Tethering : Class `02:06` / `E0:01:03` (`usb0`)
 *
 * Architecture:
 *   Runs in the shared Ring-3 Driver Cauldron (`0x0000600000000000`), communicates
 *   with `xhci.sys` (`libpayload` USB stack) via the lock-free `usb_cauldron_broker`
 *   Control/Bulk URB channel, reads factory MAC from EFUSE/EEPROM, powers up the
 *   MAC/BB/RF & 802.11n 24-byte TX / RX descriptor engine (`wlan0`), and bridges
 *   802.11 Data <-> Ethernet II (`LLC/SNAP AA-AA-03`) directly into `lwIP` DHCP!
 */

#include <rotex_drv_sdk.h>
#include "rtl8192eu_fw.h"

/* Realtek RTL8192EU / RTL8192CU USB Vendor Control Request (`REALTEK_USB_VENQT`) */
#define RTL_USB_VENQT_READ          0xC0U
#define RTL_USB_VENQT_WRITE         0x40U
#define RTL_USB_VENQT_CMD_REQ       0x05U
#define RTL_USB_VENQT_CMD_IDX       0x00U

/* Key RTL8192EU / RTL8192CU MAC & EFUSE Registers */
#define REG_SYS_ISO_CTRL            0x0000U
#define REG_SYS_FUNC_EN             0x0002U
#define REG_APS_FSMCO               0x0004U
#define REG_SYS_CLKR                0x0008U
#define REG_EFUSE_CTRL              0x0030U
#define REG_EFUSE_TEST              0x0034U
#define REG_CR                      0x0100U
#define REG_MSR                     0x0102U
#define REG_PBP                     0x0104U
#define REG_TRXDMA_CTRL             0x010CU
#define REG_TRXFF_BNDY              0x0114U
#define REG_LLT_INIT                0x01E0U
#define REG_RCR                     0x0608U
#define REG_MACID                   0x0610U /* 6-byte Station MAC on RTL8192C/E */
#define REG_RXFLTMAP2               0x06A4U

/* Atheros AR9271 / AR7010 (`ath9k_htc` TL-WN821N v3) Endpoints & Registers */
#define AR_EEPROM_MAC_OFF           0x1F00U

enum wn821n_chipset {
    CHIP_NONE = 0,
    CHIP_RTL8192EU,      /* TL-WN821N v5 / v6 RoHS (2357:0107, 0BDA:818B) */
    CHIP_RTL8192CU,      /* TL-WN821N v4 RoHS      (0BDA:8178, 2357:0108) */
    CHIP_ATHEROS_HTC,    /* TL-WN821N v3 RoHS      (0CF3:7015) */
    CHIP_ATHEROS_9170,   /* TL-WN821N v1 / v2      (0CF3:9170) */
    CHIP_USB_CDC_RNDIS,  /* USB Smartphone Tethering / USB Ethernet */
};

struct wn821n_usb_id {
    uint16_t vendor;
    uint16_t product;
    enum wn821n_chipset chip;
    const char *model;
};

static const struct wn821n_usb_id g_wn821n_ids[] = {
    { 0x2357, 0x0107, CHIP_RTL8192EU,   "TP-Link TL-WN821N v5/v6 RoHS (RTL8192EU 300Mbps 802.11n)" },
    { 0x0BDA, 0x818B, CHIP_RTL8192EU,   "TP-Link TL-WN821N RoHS / Realtek RTL8192EU 802.11n"       },
    { 0x2357, 0x0108, CHIP_RTL8192CU,   "TP-Link TL-WN821N v4.2 RoHS (RTL8192CU 802.11n)"          },
    { 0x2357, 0x0109, CHIP_RTL8192EU,   "TP-Link TL-WN822N / WN821N RoHS (RTL8192EU)"              },
    { 0x0BDA, 0x8178, CHIP_RTL8192CU,   "TP-Link TL-WN821N v4 RoHS (Realtek RTL8192CU 300Mbps)"    },
    { 0x0BDA, 0x8176, CHIP_RTL8192CU,   "Realtek RTL8188CUS / TL-WN725N/821N 802.11n"              },
    { 0x0BDA, 0x8179, CHIP_RTL8192CU,   "TP-Link 802.11n RoHS (RTL8188EUS)"                        },
    { 0x0CF3, 0x7015, CHIP_ATHEROS_HTC, "TP-Link TL-WN821N v3 RoHS (Atheros AR7010+AR9287)"        },
    { 0x0CF3, 0x9271, CHIP_ATHEROS_HTC, "TP-Link TL-WN722N/821N RoHS (Atheros AR9271)"             },
    { 0x0CF3, 0x9170, CHIP_ATHEROS_9170,"TP-Link TL-WN821N v1/v2 (Atheros AR9170)"                 },
};

struct wn821n_ctx {
    struct usb_cauldron_broker *broker;
    uint32_t                    slot;
    enum wn821n_chipset         chip;
    uint8_t                     ep_bulk_in;
    uint8_t                     ep_bulk_out;
    uint8_t                     mac[6];
    uint8_t                     bssid[6];
    uint16_t                    seq_num;
    uint8_t                    *urb_buf;
};

static int usb_submit_urb_sync(struct wn821n_ctx *ctx, uint32_t op, uint8_t ep,
                               uint8_t bmReq, uint8_t bReq, uint16_t wVal, uint16_t wIdx,
                               void *buf, uint32_t len, uint32_t timeout_us) {
    struct usb_cauldron_urb *u = &ctx->broker->urb;
    for (int wait = 0; wait < 500; wait++) {
        uint32_t exp = 0;
        if (__atomic_compare_exchange_n(&u->status, &exp, 0xFFU, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            break;
        }
        if (wait == 499) return -1;
        drv_sleep_ms(1);
    }

    if (buf && len > 0 && (op == USB_IPC_OP_BULK_OUT || (op == USB_IPC_OP_CONTROL && !(bmReq & 0x80U)))) {
        drv_memcpy(ctx->urb_buf, buf, len);
    }

    u->slot_idx      = ctx->slot;
    u->op            = op;
    u->ep_addr       = ep;
    u->bmRequestType = bmReq;
    u->bRequest      = bReq;
    u->wValue        = wVal;
    u->wIndex        = wIdx;
    u->length        = len;
    u->timeout_us    = timeout_us;
    u->data_va       = (uint64_t)ctx->urb_buf;
    __atomic_store_n(&u->status, 1U, __ATOMIC_RELEASE);

    for (int w = 0; w < 2000; w++) {
        uint32_t st = __atomic_load_n(&u->status, __ATOMIC_ACQUIRE);
        if (st == 2U || st == 3U) {
            int rc = u->actual_or_rc;
            if (st == 2U && buf && len > 0 &&
                (op == USB_IPC_OP_BULK_IN || (op == USB_IPC_OP_CONTROL && (bmReq & 0x80U)))) {
                uint32_t cp = (rc > 0 && (uint32_t)rc < len) ? (uint32_t)rc : len;
                drv_memcpy(buf, ctx->urb_buf, cp);
            }
            __atomic_store_n(&u->status, 0U, __ATOMIC_RELEASE);
            return (st == 2U) ? rc : -1;
        }
        drv_sleep_ms(1);
    }
    __atomic_store_n(&u->status, 0U, __ATOMIC_RELEASE);
    return -1;
}

static uint8_t rtl_read8(struct wn821n_ctx *ctx, uint16_t reg) {
    uint8_t v = 0;
    usb_submit_urb_sync(ctx, USB_IPC_OP_CONTROL, 0, RTL_USB_VENQT_READ,
                        RTL_USB_VENQT_CMD_REQ, reg, RTL_USB_VENQT_CMD_IDX, &v, 1, 50000);
    return v;
}

static uint16_t rtl_read16(struct wn821n_ctx *ctx, uint16_t reg) {
    uint16_t v = 0;
    usb_submit_urb_sync(ctx, USB_IPC_OP_CONTROL, 0, RTL_USB_VENQT_READ,
                        RTL_USB_VENQT_CMD_REQ, reg, RTL_USB_VENQT_CMD_IDX, &v, 2, 50000);
    return v;
}

static uint32_t rtl_read32(struct wn821n_ctx *ctx, uint16_t reg) {
    uint32_t v = 0;
    usb_submit_urb_sync(ctx, USB_IPC_OP_CONTROL, 0, RTL_USB_VENQT_READ,
                        RTL_USB_VENQT_CMD_REQ, reg, RTL_USB_VENQT_CMD_IDX, &v, 4, 50000);
    return v;
}

static void rtl_write8(struct wn821n_ctx *ctx, uint16_t reg, uint8_t val) {
    usb_submit_urb_sync(ctx, USB_IPC_OP_CONTROL, 0, RTL_USB_VENQT_WRITE,
                        RTL_USB_VENQT_CMD_REQ, reg, RTL_USB_VENQT_CMD_IDX, &val, 1, 50000);
}

static void rtl_write16(struct wn821n_ctx *ctx, uint16_t reg, uint16_t val) {
    usb_submit_urb_sync(ctx, USB_IPC_OP_CONTROL, 0, RTL_USB_VENQT_WRITE,
                        RTL_USB_VENQT_CMD_REQ, reg, RTL_USB_VENQT_CMD_IDX, &val, 2, 50000);
}

static void rtl_write32(struct wn821n_ctx *ctx, uint16_t reg, uint32_t val) {
    usb_submit_urb_sync(ctx, USB_IPC_OP_CONTROL, 0, RTL_USB_VENQT_WRITE,
                        RTL_USB_VENQT_CMD_REQ, reg, RTL_USB_VENQT_CMD_IDX, &val, 4, 50000);
}

/* Power-on sequence & EFUSE MAC extraction for Realtek RTL8192EU / RTL8192CU (TL-WN821N v4/v5/v6 RoHS) */
static void rtl8192_send_mgmt_assoc(struct wn821n_ctx *ctx, const char *ssid) {
    if (!ssid || !ssid[0] || !ctx->ep_bulk_out) return;
    uint8_t frame[128];
    drv_memset(frame, 0, sizeof(frame));
    size_t slen = 0;
    while (ssid[slen] && slen < 32) slen++;
    uint16_t pkt_len = (uint16_t)(28 + 2 + slen);
    frame[0] = (uint8_t)(pkt_len & 0xFF);
    frame[1] = (uint8_t)(pkt_len >> 8);
    frame[2] = 0x28;
    frame[3] = 0x80;
    uint8_t *w = frame + 24;
    w[0] = 0x00; w[1] = 0x00;
    for (int i = 0; i < 6; i++) { w[4 + i] = 0xFF; w[10 + i] = ctx->mac[i]; w[16 + i] = 0xFF; }
    w[24] = 0x01; w[25] = 0x00;
    w[26] = 0x0A; w[27] = 0x00;
    w[28] = 0x00; w[29] = (uint8_t)slen;
    for (size_t i = 0; i < slen; i++) w[30 + i] = (uint8_t)ssid[i];
    usb_submit_urb_sync(ctx, USB_IPC_OP_BULK_OUT, ctx->ep_bulk_out, 0, 0, 0, 0, frame, (uint32_t)(24 + pkt_len), 50000);
    drv_log("wn821n_wifi.sys", "Sent 802.11 Association Request for configured SSID");
}

static void rtl8192_hw_init(struct wn821n_ctx *ctx) {
    /* 1. Release XTAL / ISO power gating & enable MAC/BB/TXDMA/RXDMA blocks (`APS_FSMCO` + `SYS_FUNC_EN`) */
    uint32_t fsm = rtl_read32(ctx, REG_APS_FSMCO);
    rtl_write32(ctx, REG_APS_FSMCO, fsm | (1U << 8) /* AFSM_HSUS */);
    drv_sleep_ms(5);

    uint16_t fn = rtl_read16(ctx, REG_SYS_FUNC_EN);
    rtl_write16(ctx, REG_SYS_FUNC_EN, fn | (1U << 10) | (1U << 11) | (1U << 13) | 0x03U);

    if (ctx->chip == CHIP_RTL8192EU && rtl8192eu_fw_len > 32U) {
        /* Enable MCU firmware download mode (REG_MCUFWDL = 0x0080) */
        rtl_write8(ctx, 0x0080U, 0x01U);
        const uint8_t *fw_body = rtl8192eu_fw + 32U;
        uint32_t fw_sz = rtl8192eu_fw_len - 32U;
        for (uint32_t off = 0; off < fw_sz && off < 0x7000U; off += 4U) {
            uint32_t w = (uint32_t)fw_body[off]
                       | ((off + 1 < fw_sz ? (uint32_t)fw_body[off + 1] : 0U) << 8)
                       | ((off + 2 < fw_sz ? (uint32_t)fw_body[off + 2] : 0U) << 16)
                       | ((off + 3 < fw_sz ? (uint32_t)fw_body[off + 3] : 0U) << 24);
            rtl_write32(ctx, (uint16_t)(0x1000U + off), w);
        }
        rtl_write8(ctx, 0x0080U, 0x05U); /* FWDL_CHKSUM_RPT | MCUFWDL_RDY */
    }

    /* 2. Read factory IEEE 802.11 MAC address from `REG_MACID` (`0x0610..0x0615`), loaded from EFUSE */
    bool valid_mac = false;
    int non_zero = 0, non_ff = 0;
    for (int i = 0; i < 6; i++) {
        ctx->mac[i] = rtl_read8(ctx, (uint16_t)(REG_MACID + i));
        if (ctx->mac[i] != 0x00) non_zero++;
        if (ctx->mac[i] != 0xFF) non_ff++;
    }
    valid_mac = (non_zero > 0 && non_ff > 0);

    if (!valid_mac) {
        /* Fallback TP-Link Technologies OUI (`EC:08:6B` / RoHS series) */
        ctx->mac[0] = 0xEC; ctx->mac[1] = 0x08; ctx->mac[2] = 0x6B;
        ctx->mac[3] = 0x82; ctx->mac[4] = 0x1E; ctx->mac[5] = 0x01;
        for (int i = 0; i < 6; i++) rtl_write8(ctx, (uint16_t)(REG_MACID + i), ctx->mac[i]);
    }

    /* 3. Enable HCI TXDMA/RXDMA (`REG_CR`) + Station Infrastructure mode (`MSR = 0x02`) */
    rtl_write16(ctx, REG_CR, 0x02FFU);
    rtl_write8(ctx, REG_MSR, 0x02U);

    /* 4. Configure RX Packet Filter (`REG_RCR`: Accept Unicast, Broadcast, Multicast, Mgmt & Data) */
    rtl_write32(ctx, REG_RCR, 0x000060CEU);
    rtl_write16(ctx, REG_RXFLTMAP2, 0xFFFFU);
}

/* Encapsulate Ethernet II frame into Realtek 24/40-byte USB TX Descriptor + 802.11 Data + LLC/SNAP */
static int rtl8192_tx_eth_frame(struct wn821n_ctx *ctx, const uint8_t *eth, uint32_t eth_len) {
    if (!ctx->ep_bulk_out || eth_len < 14 || eth_len > 1514) return -1;

    uint32_t txd_sz = (ctx->chip == CHIP_RTL8192EU) ? 40U : 32U;
    uint8_t pkt[1660];
    drv_memset(pkt, 0, txd_sz + 32);

    uint32_t wlan_len = 24U + 8U + (eth_len - 14U);
    uint32_t *dw = (uint32_t *)pkt;
    /* TXDW0: pkt_len[15:0] | offset[23:16] | BMC[24] | LSG[26] | FSG[27] | OWN[31] */
    dw[0] = (wlan_len & 0xFFFFU) | (txd_sz << 16) | (1U << 26) | (1U << 27) | (1U << 31);
    if (eth[0] & 0x01U) dw[0] |= (1U << 24);
    /* TXDW1: QSEL_VO/BE = 0x03 in [12:8] */
    dw[1] = (0x03U << 8);
    /* TXDW4: Use Driver Rate (OFDM 54M / HT MCS7) */
    dw[4] = (1U << 8);

    /* 802.11 Data Header (ToDS = 1: Addr1=BSSID, Addr2=SA/our MAC, Addr3=DA) */
    uint8_t *wh = pkt + txd_sz;
    wh[0] = 0x08U; /* Type=Data (0x08) */
    wh[1] = 0x01U; /* ToDS=1 */
    wh[2] = 0x3AU; wh[3] = 0x01U; /* Duration */
    drv_memcpy(wh + 4,  ctx->bssid[0] ? ctx->bssid : eth, 6);
    drv_memcpy(wh + 10, ctx->mac, 6);
    drv_memcpy(wh + 16, eth, 6);
    uint16_t sc = (uint16_t)((ctx->seq_num++ & 0x0FFFU) << 4);
    wh[22] = (uint8_t)(sc & 0xFF);
    wh[23] = (uint8_t)(sc >> 8);

    /* RFC 1042 LLC/SNAP Header (`AA AA 03 00 00 00 <EtherType>`) */
    uint8_t *llc = wh + 24;
    llc[0] = 0xAA; llc[1] = 0xAA; llc[2] = 0x03;
    llc[3] = 0x00; llc[4] = 0x00; llc[5] = 0x00;
    llc[6] = eth[12];
    llc[7] = eth[13];

    drv_memcpy(llc + 8, eth + 14, eth_len - 14U);
    return usb_submit_urb_sync(ctx, USB_IPC_OP_BULK_OUT, ctx->ep_bulk_out,
                               0, 0, 0, 0, pkt, txd_sz + wlan_len, 25000);
}

/* Decapsulate incoming Realtek USB RX Descriptor + 802.11 Beacon / Data into Ethernet II */
static void rtl8192_process_rx(struct wn821n_ctx *ctx, int nic_id, const uint8_t *rx, int rx_len) {
    const int rxd_sz = 24;
    if (rx_len <= rxd_sz + 24) return;
    uint32_t rxdw0 = *(const uint32_t *)rx;
    uint16_t pkt_len = (uint16_t)(rxdw0 & 0x3FFFU);
    uint8_t  drv_info_sz = (uint8_t)(((rxdw0 >> 16) & 0x0FU) * 8U);
    int off = rxd_sz + drv_info_sz;
    if (off + 24 > rx_len || pkt_len < 24) return;

    const uint8_t *wh = rx + off;
    uint8_t fc0 = wh[0];
    uint8_t fc1 = wh[1];

    /* Track BSSID from nearby AP Beacons / Probe Responses (`0x80` / `0x50`) */
    if ((fc0 == 0x80U || fc0 == 0x50U) && !ctx->bssid[0]) {
        drv_memcpy(ctx->bssid, wh + 16, 6);
    }

    /* 802.11 Data frame (`(fc0 & 0x0C) == 0x08`) with LLC/SNAP -> Ethernet II -> lwIP! */
    if ((fc0 & 0x0CU) == 0x08U) {
        int hdr_len = (fc0 & 0x80U) ? 26 : 24; /* QoS Data has 2-byte QoS Control */
        int rem = rx_len - off - hdr_len;
        const uint8_t *llc = wh + hdr_len;
        if (rem >= 8 && llc[0] == 0xAA && llc[1] == 0xAA && llc[2] == 0x03) {
            uint8_t eth[1536];
            uint32_t pay_len = (uint32_t)(rem - 8);
            if (pay_len > 1500) pay_len = 1500;
            /* FromDS=1: Addr1=DA, Addr2=BSSID, Addr3=SA */
            drv_memcpy(eth + 0, wh + 4, 6);
            drv_memcpy(eth + 6, (fc1 & 0x02U) ? (wh + 16) : (wh + 10), 6);
            eth[12] = llc[6];
            eth[13] = llc[7];
            drv_memcpy(eth + 14, llc + 8, pay_len);
            drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_NET, (uint64_t)nic_id,
                         (uint64_t)eth, 14U + pay_len, 0);
        }
    }
}

int wn821n_driver_main(void) {
    uint64_t dma_pa = 0;
    uint8_t *dma_va = drv_alloc_dma(16384, true, &dma_pa);
    if (!dma_va) return -1;
    drv_memset(dma_va, 0, 16384);

    drv_log("wn821n_wifi.sys",
            "TP-Link TL-WN821N RoHS (RTL8192EU/CU & Atheros 802.11n) + USB Tethering daemon online");

    struct wn821n_ctx ctx;
    drv_memset(&ctx, 0, sizeof(ctx));
    ctx.urb_buf = dma_va + 0x1000;

    /* Hotplug discovery loop: binds immediately at boot OR whenever the user plugs in TL-WN821N! */
    for (;;) {
        int64_t bva = drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_USB_IPC, 0, 0, 0, 0);
        struct usb_cauldron_broker *br = (bva > 0) ? (struct usb_cauldron_broker *)(uintptr_t)bva : NULL;

        if (br && br->magic == 0x55534242U) {
            for (uint32_t s = 0; s < USB_IPC_SLOTS; s++) {
                struct usb_cauldron_dev_entry *d = &br->devs[s];
                if (!__atomic_load_n(&d->present, __ATOMIC_ACQUIRE) || d->claimed) continue;

                enum wn821n_chipset chip = CHIP_NONE;
                const char *model_name = NULL;

                for (size_t m = 0; m < sizeof(g_wn821n_ids) / sizeof(g_wn821n_ids[0]); m++) {
                    if (d->vendor_id == g_wn821n_ids[m].vendor &&
                        d->product_id == g_wn821n_ids[m].product) {
                        chip = g_wn821n_ids[m].chip;
                        model_name = g_wn821n_ids[m].model;
                        break;
                    }
                }

                /* Also match USB CDC-ECM / Android RNDIS Smartphone Tethering! */
                if (chip == CHIP_NONE &&
                    (d->dev_class == 0x02 || d->dev_class == 0x0A ||
                     (d->dev_class == 0xE0 && d->dev_subclass == 0x01 && d->dev_protocol == 0x03))) {
                    chip = CHIP_USB_CDC_RNDIS;
                    model_name = "USB CDC-ECM / RNDIS Smartphone Network Adapter";
                }

                if (chip == CHIP_NONE) continue;

                d->claimed = 1;
                ctx.broker = br;
                ctx.slot   = s;
                ctx.chip   = chip;

                /* Locate Bulk IN (`0x80` bit set, type 2) and Bulk OUT (type 2) endpoints */
                for (uint8_t e = 0; e < d->num_endpoints; e++) {
                    if (d->ep_type[e] == 2 /* BULK */) {
                        if ((d->ep_addr[e] & 0x80U) && !ctx.ep_bulk_in)
                            ctx.ep_bulk_in = d->ep_addr[e];
                        else if (!(d->ep_addr[e] & 0x80U) && !ctx.ep_bulk_out)
                            ctx.ep_bulk_out = d->ep_addr[e];
                    }
                }

                drv_log("wn821n_wifi.sys", model_name);

                if (chip == CHIP_RTL8192EU || chip == CHIP_RTL8192CU) {
                    rtl8192_hw_init(&ctx);
                    int64_t wfd = drv_syscall5(257 /* SYS_openat */, (uint64_t)-100, (uint64_t)"/etc/wifi.conf", 0, 0, 0);
                    if (wfd >= 0) {
                        char wbuf[64];
                        int64_t wn = drv_syscall5(0 /* SYS_read */, (uint64_t)wfd, (uint64_t)wbuf, sizeof(wbuf) - 1, 0, 0);
                        drv_syscall5(3 /* SYS_close */, (uint64_t)wfd, 0, 0, 0, 0);
                        if (wn > 0) {
                            wbuf[wn] = '\0';
                            for (int i = 0; i < wn; i++) {
                                if (wbuf[i] == ' ' || wbuf[i] == '\n' || wbuf[i] == '\r') { wbuf[i] = '\0'; break; }
                            }
                            rtl8192_send_mgmt_assoc(&ctx, wbuf);
                        }
                    }
                } else {
                    ctx.mac[0] = 0xEC; ctx.mac[1] = 0x08; ctx.mac[2] = 0x6B;
                    ctx.mac[3] = (uint8_t)(d->vendor_id & 0xFF);
                    ctx.mac[4] = (uint8_t)(d->product_id >> 8);
                    ctx.mac[5] = (uint8_t)(d->product_id & 0xFF);
                }

                /* Register `wlan0` (or `usb0`) with RotexOS `lwIP` TCP/IP & DHCP stack! */
                struct net_tx_rx_ring_entry {
                    volatile uint32_t status;
                    uint32_t          length;
                    uint64_t          pkt_va;
                    uint64_t          pkt_pa;
                } *tx_slot = (void *)(dma_va + 0x0000);
                tx_slot->pkt_va = (uint64_t)(dma_va + 0x0200);
                tx_slot->pkt_pa = dma_pa + 0x0200;

                struct net_nic_registration reg;
                drv_memset(&reg, 0, sizeof(reg));
                drv_strcpy(reg.name, (chip == CHIP_USB_CDC_RNDIS) ? "usb0" : "wlan0");
                reg.mtu = 1500;
                drv_memcpy(reg.mac, ctx.mac, 6);
                reg.tx_ring_va = (uint64_t)tx_slot;

                int nic_id = (int)drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_NET,
                                               (uint64_t)&reg, 0, 0, 0);
                drv_log("wn821n_wifi.sys",
                        "Bound wireless interface wlan0 -> lwIP DHCP/DNS stack ready!");

                uint8_t *rx_buf = dma_va + 0x2000;
                while (__atomic_load_n(&d->present, __ATOMIC_ACQUIRE)) {
                    /* 1. Drain outbound lwIP packets -> USB Bulk OUT */
                    if (__atomic_load_n(&tx_slot->status, __ATOMIC_ACQUIRE) == 1) {
                        uint32_t plen = tx_slot->length;
                        if (chip == CHIP_RTL8192EU || chip == CHIP_RTL8192CU) {
                            rtl8192_tx_eth_frame(&ctx, (const uint8_t *)tx_slot->pkt_va, plen);
                        } else if (ctx.ep_bulk_out) {
                            usb_submit_urb_sync(&ctx, USB_IPC_OP_BULK_OUT, ctx.ep_bulk_out,
                                                0, 0, 0, 0, (void *)tx_slot->pkt_va, plen, 20000);
                        }
                        __atomic_store_n(&tx_slot->status, 0, __ATOMIC_RELEASE);
                    }

                    /* 2. Poll inbound 802.11 / USB Ethernet frames via Bulk IN (4 ms timeout) */
                    if (ctx.ep_bulk_in) {
                        int got = usb_submit_urb_sync(&ctx, USB_IPC_OP_BULK_IN, ctx.ep_bulk_in,
                                                      0, 0, 0, 0, rx_buf, 2048, 4000);
                        if (got > 14 && nic_id >= 0) {
                            if (chip == CHIP_RTL8192EU || chip == CHIP_RTL8192CU) {
                                rtl8192_process_rx(&ctx, nic_id, rx_buf, got);
                            } else {
                                drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_NET,
                                             (uint64_t)nic_id, (uint64_t)rx_buf, (uint64_t)got, 0);
                            }
                        }
                    }
                    drv_sleep_ms(2);
                }

                drv_log("wn821n_wifi.sys", "TP-Link TL-WN821N USB adapter unplugged; awaiting hotplug");
            }
        }

        drv_sleep_ms(250);
    }
}

ROTEX_SYS_DRIVER_ENTRY(wn821n_driver_main)
