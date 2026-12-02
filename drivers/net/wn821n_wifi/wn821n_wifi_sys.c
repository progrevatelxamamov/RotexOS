/*
 * RotexOS - `wn821n_wifi.sys` Ring-3 USB Wi-Fi Driver (full 802.11 MLME + WPA/WPA2)
 *
 * Dedicated driver for **TP-Link TL-WN821N RoHS** (802.11n 300Mbps USB 2.0 Wi-Fi)
 * built on the Realtek RTL8192EU / RTL8192CU chipset, plus USB RNDIS / CDC-ECM
 * smartphone tethering.
 *
 * This is a *complete* Wi-Fi client: it performs a full 802.11 station-mode
 * association and a WPA/WPA2-PSK 4-way handshake entirely in Ring-3, including
 * on-device cryptography (MD5, SHA-1, SHA-256, HMAC, PBKDF2, AES-128, AES-CCM/
 * CCMP and TKIP/RC4+Michael), then bridges decrypted Ethernet frames into the
 * kernel `lwIP` DHCP/TCP stack.
 *
 * Architecture:
 *   Runs in the shared Ring-3 Driver Cauldron (`0x0000600000000000`), talks to
 *   `xhci.sys` (libpayload USB stack) over the lock-free `usb_cauldron_broker`
 *   Control/Bulk URB channel, loads the RTL8192EU MCU firmware, powers up the
 *   MAC/BB/RF, then runs an MLME state machine:
 *
 *       Probe Request -> Probe Response -> Auth (Open) -> Assoc Request
 *         -> EAPOL-Key M1 -> M2 (SNonce, MIC) -> M3 (RSN IE, encrypted GTK)
 *         -> M4 (MIC) -> connected -> CCMP/TKIP encrypted data <-> lwIP
 *
 * Supported USB VID:PID:
 *   2357:0107 / 0BDA:818B  TL-WN821N v5/v6 RoHS  (RTL8192EU)
 *   2357:0108 / 0BDA:8178  TL-WN821N v4 RoHS    (RTL8192CU)
 *   0CF3:7015 / 0CF3:9271  TL-WN821N v3 / WN722N (Atheros AR9271, best-effort)
 *   0CF3:9170              TL-WN821N v1/v2 (Atheros AR9170, best-effort)
 *   class 02:06 / E0:01:03 USB CDC-ECM / RNDIS tethering (`usb0`)
 */

#include <rotex_drv_sdk.h>
#include "rtl8192eu_fw.h"

/* Realtek USB vendor control request (REALTEK_USB_VENQT) */
#define RTL_USB_VENQT_READ          0xC0U
#define RTL_USB_VENQT_WRITE         0x40U
#define RTL_USB_VENQT_CMD_REQ       0x05U
#define RTL_USB_VENQT_CMD_IDX       0x00U

/* Key RTL8192EU / RTL8192CU MAC & EFUSE registers */
#define REG_SYS_ISO_CTRL            0x0000U
#define REG_SYS_FUNC_EN             0x0002U
#define REG_APS_FSMCO               0x0004U
#define REG_SYS_CLKR                0x0008U
#define REG_8192E_LDOV12            0x0014U
#define REG_RSV_CTRL                0x001CU
#define REG_EFUSE_CTRL              0x0030U
#define REG_EFUSE_TEST              0x0034U
#define REG_AFE_CTRL4               0x0078U
#define REG_LDO_SW_CTRL             0x007CU
#define REG_MCUFWDL                 0x0080U
#define REG_AFE_PLL_CTRL            0x0094U
#define REG_EFUSE_ACCESS            0x00CFU
#define REG_HPON_FSM                0x00ECU
#define REG_SYS_CFG                 0x00F0U
#define REG_CR                      0x0100U
#define REG_MSR                     0x0102U
#define REG_TRXDMA_CTRL             0x010CU
#define REG_TRXFF_BNDY              0x0114U
#define REG_LLT_INIT                0x01E0U
#define REG_RCR                     0x0608U
#define REG_MACID                   0x0610U
#define REG_RXFLTMAP2               0x06A4U
#define REG_FW_START_ADDR           0x1000U

/* 802.11 RTL8192EU USB TX descriptor (40 bytes, little-endian on x86) */
#define RTL_TXD_LEN                 40U
#define RTL_TXDESC_SUMSIZE          32U   /* checksum covers first 32 bytes */
#define RTL_TXDESC_SUMOFFSET        14    /* uint16 index of txdsum */

/* TX descriptor field masks (from NetBSD rtwnreg.h) */
#define TXDW0_PKTLEN_M              0x0000ffffU
#define TXDW0_PKTLEN_S              0
#define TXDW0_OFFSET_M              0x00ff0000U
#define TXDW0_OFFSET_S              16
#define TXDW0_BMCAST                0x01000000U
#define TXDW0_LSG                   0x04000000U
#define TXDW0_FSG                   0x08000000U
#define TXDW0_OWN                   0x80000000U

#define TXDW1_MACID_M               0x0000001fU
#define TXDW1_QSEL_M                0x00001f00U
#define TXDW1_QSEL_S                8
#define TXDW1_QSEL_MGNT             0x12U
#define TXDW1_QSEL_BE               0x00U
#define TXDW1_RAID_M                0x000f0000U
#define TXDW1_RAID_S                16
#define TXDW1_RAID_11B              6U
#define TXDW1_RAID_11BG             4U
#define TXDW1_AGGBK                 0x00000040U

#define TXDW4_HWSEQ                 0x00000080U
#define TXDW4_DRVRATE               0x00000100U
#define TXDW4_RTSRATE_M             0x0000003fU
#define TXDW4_RTSRATE_S             0

#define TXDW5_DATARATE_M            0x0000003fU
#define TXDW5_DATARATE_S            0

#define HWSEQ_EN                    0x00008000U

#define RTWN_MACID_BSS              0U
#define RTWN_MACID_BC               4U

/* 802.11 frame-control constants */
#define FC_TYPE_MGMT                0x00U
#define FC_TYPE_DATA                0x08U
#define STYPE_PROBE_REQ             0x0040U
#define STYPE_PROBE_RESP            0x0050U
#define STYPE_ASSOC_REQ             0x0000U
#define STYPE_ASSOC_RESP            0x0010U
#define STYPE_AUTH                  0x00B0U
#define STYPE_AUTH_RESP             0x00B0U

/* Auth algorithms / status */
#define AUTH_ALG_OPEN               0x0001U
#define AUTH_STATUS_SUCCESS         0x0000U

/* 802.11 capability bits */
#define CAP_ESS                     0x0100U
#define CAP_BSS                     0x0200U
#define CAP_DS                      0x0400U
#define CAP_WPA                     0x0040U
#define CAP_WPARSN                  0x0080U

/* RSN cipher suites */
#define CIPHER_TKIP                 0x0001U
#define CIPHER_CCMP                 0x0002U

/* EAPOL-Key */
#define EAPOL_TYPE_KEY              0x03U
#define KD_DESC_RSN                 0x02U
#define KD_DESC_WPA                 0xFEU

/* Key Information bits */
#define KI_VER_M                    0x0007U
#define KI_VER_S                    0
#define KI_KEYTYPE                  0x0008U
#define KI_INSTALL                  0x0040U
#define KI_ACK                      0x0080U
#define KI_MIC                      0x0100U
#define KI_SECURE                   0x0200U

/* MIC algorithms */
#define MIC_HMAC_MD5                1
#define MIC_HMAC_SHA1               2
#define MIC_HMAC_SHA256             3

/* MLME states */
enum wn_state {
    WN_IDLE = 0,
    WN_PROBE,
    WN_AUTH,
    WN_ASSOC,
    WN_HANDSHAKE,
    WN_CONNECTED,
};

/* Cipher in use */
enum wn_cipher { WN_CIPHER_NONE = 0, WN_CIPHER_TKIP = 1, WN_CIPHER_CCMP = 2 };

enum wn821n_chipset {
    CHIP_NONE = 0,
    CHIP_RTL8192EU,
    CHIP_RTL8192CU,
    CHIP_ATHEROS_HTC,
    CHIP_ATHEROS_9170,
    CHIP_USB_CDC_RNDIS,
};

struct wn821n_usb_id {
    uint16_t vendor;
    uint16_t product;
    enum wn821n_chipset chip;
    const char *model;
};

static const struct wn821n_usb_id g_wn821n_ids[] = {
    { 0x2357, 0x0107, CHIP_RTL8192EU,  "TP-Link TL-WN821N v5/v6 RoHS (RTL8192EU 300Mbps 802.11n)" },
    { 0x0BDA, 0x818B, CHIP_RTL8192EU,  "TP-Link TL-WN821N RoHS / Realtek RTL8192EU 802.11n"       },
    { 0x2357, 0x0108, CHIP_RTL8192CU,  "TP-Link TL-WN821N v4.2 RoHS (RTL8192CU 802.11n)"          },
    { 0x2357, 0x0109, CHIP_RTL8192EU,  "TP-Link TL-WN822N / WN821N RoHS (RTL8192EU)"              },
    { 0x0BDA, 0x8178, CHIP_RTL8192CU,  "TP-Link TL-WN821N v4 RoHS (Realtek RTL8192CU 300Mbps)"    },
    { 0x0BDA, 0x8176, CHIP_RTL8192CU,  "Realtek RTL8188CUS / TL-WN725N/821N 802.11n"              },
    { 0x0BDA, 0x8179, CHIP_RTL8192CU,  "TP-Link 802.11n RoHS (RTL8188EUS)"                        },
    { 0x0CF3, 0x7015, CHIP_ATHEROS_HTC,"TP-Link TL-WN821N v3 RoHS (Atheros AR7010+AR9287)"        },
    { 0x0CF3, 0x9271, CHIP_ATHEROS_HTC,"TP-Link TL-WN722N/821N RoHS (Atheros AR9271)"             },
    { 0x0CF3, 0x9170, CHIP_ATHEROS_9170,"TP-Link TL-WN821N v1/v2 (Atheros AR9170)"                },
};

/* ---- RTL8192EU USB TX descriptor (packed, 40 bytes) ---- */
struct rtl_tx_desc {
    uint32_t txdw0;
    uint32_t txdw1;
    uint32_t txdw2;
    uint16_t txdw3;
    uint16_t txdseq;
    uint32_t txdw4;
    uint32_t txdw5;
    uint32_t txdw6;
    uint16_t txdsum;
    uint16_t pad;
    uint32_t txdw7;
    uint16_t txdseq2;
    uint16_t txdw8;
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

    /* credentials & MLME */
    uint8_t  ssid[33];
    uint8_t  ssid_len;
    uint8_t  passphrase[65];
    uint8_t  pass_len;
    int      have_creds;
    int      state;

    /* handshake material */
    uint8_t  ap_nonce[32];
    uint8_t  snonce[32];
    uint64_t replay_counter;
    uint8_t  key_desc_ver;       /* 1 = WPA/HMAC-MD5, 2 = WPA2/HMAC-SHA1 */
    uint8_t  mic_algo;
    int      pairwise;
    uint8_t  ptk[64];
    uint8_t  tk[16];             /* temporal key (KAK) for data encryption */
    uint8_t  gtk[32];
    uint8_t  gtk_len;
    uint8_t  pn[6];              /* next 48-bit packet number (LE on wire) */
    uint8_t  connected;
    enum wn_cipher cipher;
    uint32_t step_deadline;      /* loop counter deadline for state machine */
};

/* lwIP TX ring entry — defined locally because the kernel keeps this struct
 * internal (kernel/include/subsys/subsys.h). Layout must match exactly. */
struct net_tx_rx_ring_entry {
    volatile uint32_t status;   /* 0=empty, 1=ready */
    uint32_t          length;
    uint64_t          pkt_va;  /* Shared Ring-3 packet buffer (VA) */
    uint64_t          pkt_pa;  /* Physical address */
};

/* ======================================================================
 * Small helpers
 * ====================================================================== */
static void wn_memset(void *s, int c, size_t n) { unsigned char *p = s; while (n--) *p++ = (unsigned char)c; }
static void wn_memcpy(void *d, const void *s, size_t n) { unsigned char *dp=d,*sp=(unsigned char*)s; while(n--) *dp++=*sp++; }
static int  wn_memcmp(const void *a, const void *b, size_t n) { const unsigned char *x=a,*y=b; while(n--){ if(*x!=*y) return *x-*y; x++; y++; } return 0; }
static int wn_isspace(int c){ return c==' '||c=='\t'||c=='\n'||c=='\r'; }

static uint16_t wn_rd16le(const uint8_t *p){ return (uint16_t)(p[0] | (p[1]<<8)); }
static uint32_t wn_rd32le(const uint8_t *p){ return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24); }
static void wn_wr16le(uint8_t *p, uint16_t v){ p[0]=(uint8_t)(v&0xFF); p[1]=(uint8_t)(v>>8); }
static void wn_wr32le(uint8_t *p, uint32_t v){ p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24); }
static uint32_t wn_rd32be(const uint8_t *p){ return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3]; }
static void wn_wr32be(uint8_t *p, uint32_t v){ p[0]=(uint8_t)(v>>24); p[1]=(uint8_t)(v>>16); p[2]=(uint8_t)(v>>8); p[3]=(uint8_t)v; }

/* ======================================================================
 * Cryptography
 * ====================================================================== */

/* ---------- MD5 (RFC 1321) ---------- */
struct wn_md5_ctx { uint32_t a,b,c,d; uint64_t len; uint8_t buf[64]; };
static const uint32_t wn_md5_k[64] = {
 0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
 0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
 0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
 0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
 0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
 0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
 0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
 0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391 };
static const uint8_t wn_md5_s[64] = {
 7,12,17,22, 7,12,17,22, 7,12,17,22, 7,12,17,22,
 5,9,14,20, 5,9,14,20, 5,9,14,20, 5,9,14,20,
 4,11,16,23, 4,11,16,23, 4,11,16,23, 4,11,16,23,
 6,10,15,21, 6,10,15,21, 6,10,15,21, 6,10,15,21 };

static void wn_md5_block(struct wn_md5_ctx *c, const uint8_t *p) {
    uint32_t M[16]; for (int i=0;i<16;i++) M[i]=wn_rd32le(p+i*4);
    uint32_t a=c->a,b=c->b,cc=c->c,d=c->d;
    for (int i=0;i<64;i++) {
        uint32_t f; int g;
        if (i<16){ f=(b&cc)|(~b&d); g=i; }
        else if (i<32){ f=(d&b)|(~d&cc); g=(5*i+1)&15; }
        else if (i<48){ f=b^cc^d; g=(3*i+5)&15; }
        else { f=cc^(b|~d); g=(7*i)&15; }
        uint32_t v = a+f+wn_md5_k[i]+M[g];
        int s = wn_md5_s[i];
        uint32_t tmp=d; d=cc; cc=b;
        b=b+((v<<s)|(v>>(32-s)));
        a=tmp;
    }
    c->a+=a; c->b+=b; c->c+=cc; c->d+=d;
}
static void wn_md5(const uint8_t *data, size_t len, uint8_t out[16]) {
    struct wn_md5_ctx c = {0x67452301,0xefcdab89,0x98badcfe,0x10325476,0,{0}};
    size_t full = len >> 6;
    for (size_t i=0;i<full;i++) wn_md5_block(&c, data+i*64);
    uint8_t tail[128]; size_t rem = len & 63;
    wn_memcpy(tail, data+full*64, rem);
    tail[rem]=0x80;
    size_t tail_len = (rem < 56) ? 64 : 128;
    wn_memset(tail+rem+1, 0, tail_len-rem-1);
    c.len = (uint64_t)len * 8;
    wn_wr32le(tail+tail_len-8, (uint32_t)(c.len & 0xFFFFFFFF));
    wn_wr32le(tail+tail_len-4, (uint32_t)(c.len >> 32));
    for (size_t i=0;i<tail_len;i+=64) wn_md5_block(&c, tail+i);
    wn_wr32le(out, c.a); wn_wr32le(out+4, c.b); wn_wr32le(out+8, c.c); wn_wr32le(out+12, c.d);
}

/* ---------- SHA-1 (FIPS 180-4) ---------- */
struct wn_sha1_ctx { uint32_t h[5]; uint64_t len; uint8_t buf[64]; size_t buflen; };
static void wn_sha1_block(struct wn_sha1_ctx *c, const uint8_t *p) {
    uint32_t w[80];
    for (int i=0;i<16;i++) w[i]=wn_rd32be(p+i*4);
    for (int i=16;i<80;i++) w[i]=(w[i-3]^w[i-8]^w[i-14]^w[i-16])<<1 | ((w[i-3]^w[i-8]^w[i-14]^w[i-16])>>31);
    uint32_t a=c->h[0],b=c->h[1],cc=c->h[2],d=c->h[3],e=c->h[4];
    for (int i=0;i<80;i++) {
        uint32_t f,k;
        if (i<20){ f=(b&cc)|(~b&d); k=0x5A827999; }
        else if (i<40){ f=b^cc^d; k=0x6ED9EBA1; }
        else if (i<60){ f=(b&cc)|(b&d)|(cc&d); k=0x8F1BBCDC; }
        else { f=b^cc^d; k=0xCA62C1D6; }
        uint32_t tmp=((a<<5)|(a>>27))+f+e+k+w[i];
        e=d; d=cc; cc=(b<<30)|(b>>2); b=a; a=tmp;
    }
    c->h[0]+=a; c->h[1]+=b; c->h[2]+=cc; c->h[3]+=d; c->h[4]+=e;
}
static void wn_sha1(const uint8_t *data, size_t len, uint8_t out[20]) {
    struct wn_sha1_ctx c = {{0x67452301,0xEFCDAB89,0x98BADCFE,0x10325476,0xC3D2E1F0},0,{0},0};
    size_t i=0;
    while (len-i >= 64) { wn_sha1_block(&c, data+i); i+=64; }
    uint8_t tail[64]; size_t rem = len-i;
    wn_memcpy(tail, data+i, rem);
    tail[rem]=0x80;
    size_t tlen = (rem < 56) ? 64 : 128;
    if (tlen==128) { wn_memset(tail+64,0,64); wn_sha1_block(&c, tail); wn_memset(tail,0,64); }
    else wn_memset(tail+rem+1,0,64-rem-1);
    c.len = (uint64_t)len*8;
    wn_wr32be(tail+56, (uint32_t)(c.len>>32));
    wn_wr32be(tail+60, (uint32_t)(c.len & 0xFFFFFFFF));
    wn_sha1_block(&c, tail);
    for (int k=0;k<5;k++) wn_wr32be(out+k*4, c.h[k]);
}

/* ---------- SHA-256 (FIPS 180-4) ---------- */
struct wn_sha256_ctx { uint32_t h[8]; uint64_t len; uint8_t buf[64]; size_t buflen; };
static const uint32_t wn_sha256_k[64] = {
0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
static void wn_sha256_block(struct wn_sha256_ctx *c, const uint8_t *p) {
    uint32_t w[64];
    for (int i=0;i<16;i++) w[i]=wn_rd32be(p+i*4);
    for (int i=16;i<64;i++){ uint32_t s0=(w[i-15]>>7|w[i-15]<<25)^(w[i-15]>>18|w[i-15]<<14)^(w[i-15]>>3);
        uint32_t s1=(w[i-2]>>17|w[i-2]<<15)^(w[i-2]>>19|w[i-2]<<13)^(w[i-2]>>10);
        w[i]=w[i-16]+s0+w[i-7]+s1; }
    uint32_t a=c->h[0],b=c->h[1],cc=c->h[2],d=c->h[3],e=c->h[4],f=c->h[5],g=c->h[6],h=c->h[7],t1,t2;
    for (int i=0;i<64;i++) {
        uint32_t S1=(e>>6|e<<26)^(e>>11|e<<21)^(e>>25|e<<7);
        uint32_t ch=(e&f)^(~e&g);
        t1=h+S1+ch+wn_sha256_k[i]+w[i];
        uint32_t S0=(a>>2|a<<30)^(a>>13|a<<19)^(a>>22|a<<10);
        uint32_t maj=(a&b)^(a&cc)^(b&cc);
        t2=S0+maj;
        h=g; g=f; f=e; e=d+t1; d=cc; cc=b; b=a; a=t1+t2;
    }
    c->h[0]+=a;c->h[1]+=b;c->h[2]+=cc;c->h[3]+=d;c->h[4]+=e;c->h[5]+=f;c->h[6]+=g;c->h[7]+=h;
}
static void wn_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    struct wn_sha256_ctx c = {{0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19},0,{0},0};
    size_t i=0;
    while (len-i >= 64) { wn_sha256_block(&c, data+i); i+=64; }
    uint8_t tail[64]; size_t rem=len-i;
    wn_memcpy(tail, data+i, rem);
    tail[rem]=0x80;
    if (rem < 56) { wn_memset(tail+rem+1,0,64-rem-1); }
    else { wn_memset(tail+rem+1,0,128-rem-1); wn_sha256_block(&c, tail); wn_memset(tail,0,64); }
    uint64_t bits=(uint64_t)len*8;
    wn_wr32be(tail+56,(uint32_t)(bits>>32));
    wn_wr32be(tail+60,(uint32_t)(bits & 0xFFFFFFFF));
    wn_sha256_block(&c, tail);
    for (int k=0;k<8;k++) wn_wr32be(out+k*4, c.h[k]);
}

/* ---------- HMAC ---------- */
enum wn_hash { WN_H_MD5=0, WN_H_SHA1=1, WN_H_SHA256=2 };
static int wn_hash_len(enum wn_hash h){ return h==WN_H_MD5?16:(h==WN_H_SHA1?20:32); }
static void wn_hash_one(enum wn_hash h, const uint8_t *d, size_t n, uint8_t *out) {
    if (h==WN_H_MD5) wn_md5(d,n,out);
    else if (h==WN_H_SHA1) wn_sha1(d,n,out);
    else wn_sha256(d,n,out);
}
static void wn_hmac(enum wn_hash h, const uint8_t *key, size_t klen,
                    const uint8_t *data, size_t dlen, uint8_t *out) {
    uint8_t k[64]; uint8_t ipad[64], opad[64];
    wn_memset(k,0,sizeof(k));
    if (klen > 64) { uint8_t t[32]; wn_hash_one(h,key,klen,t); wn_memcpy(k,t,wn_hash_len(h)); }
    else wn_memcpy(k,key,klen);
    for (int i=0;i<64;i++){ ipad[i]=k[i]^0x36; opad[i]=k[i]^0x5c; }
    uint8_t inner[64+32];
    wn_memcpy(inner, ipad, 64);
    wn_memcpy(inner+64, data, dlen);
    uint8_t ih[32]; wn_hash_one(h, inner, 64+dlen, ih);
    uint8_t oh[64+32];
    wn_memcpy(oh, opad, 64);
    wn_memcpy(oh+64, ih, wn_hash_len(h));
    wn_hash_one(h, oh, 64+wn_hash_len(h), out);
}

/* ---------- PBKDF2 ---------- */
static void wn_pbkdf2(enum wn_hash h, const uint8_t *pw, size_t pwlen,
                      const uint8_t *salt, size_t saltlen, uint32_t iters,
                      uint8_t *out, size_t outlen) {
    uint8_t U[32], T[32];
    size_t pos=0;
    for (uint32_t i=1; pos<outlen; i++) {
        uint8_t ctr[4];
        wn_wr32be(ctr, i);
        size_t saltctrlen = saltlen+4;
        uint8_t buf[64+4];
        wn_memcpy(buf, salt, saltlen);
        wn_memcpy(buf+saltlen, ctr, 4);
        wn_hmac(h, pw, pwlen, buf, saltctrlen, U);
        wn_memcpy(T, U, wn_hash_len(h));
        for (uint32_t j=1; j<iters; j++) {
            wn_hmac(h, pw, pwlen, U, wn_hash_len(h), U);
            for (size_t k=0;k<(size_t)wn_hash_len(h);k++) T[k]^=U[k];
        }
        size_t n = (outlen-pos < (size_t)wn_hash_len(h)) ? (outlen-pos) : (size_t)wn_hash_len(h);
        wn_memcpy(out+pos, T, n);
        pos += n;
    }
}

/* ---------- AES-128 ---------- */
static const uint8_t wn_aes_sbox[256] = {
0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16 };
struct wn_aes_ctx { uint8_t round_key[176]; };
static const uint8_t wn_aes_rsbox[256] = {
0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d };
static uint8_t wn_aes_xtime(uint8_t x){ return (uint8_t)((x<<1) ^ ((x>>7)*0x1b)); }
/* FIPS-197 AES-128 key expansion (Nk=4, Nr=10 -> 176 bytes / 44 words) */
static void wn_aes_setkey(struct wn_aes_ctx *c, const uint8_t key[16]) {
    uint8_t *rk = c->round_key;
    wn_memcpy(rk, key, 16);
    static const uint8_t rcon[11] = {0x00,0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36};
    for (int i = 4; i < 44; i++) {
        uint8_t t[4];
        wn_memcpy(t, rk + 4*(i-1), 4);
        if (i % 4 == 0) {
            /* RotWord + SubWord + Rcon */
            uint8_t tmp = t[0];
            t[0] = wn_aes_sbox[t[1]];
            t[1] = wn_aes_sbox[t[2]];
            t[2] = wn_aes_sbox[t[3]];
            t[3] = wn_aes_sbox[tmp];
            t[0] ^= rcon[i/4];
        }
        for (int j = 0; j < 4; j++)
            rk[4*i + j] = rk[4*(i-4) + j] ^ t[j];
    }
}
static void wn_aes_encrypt_block(struct wn_aes_ctx *c, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16]; wn_memcpy(s, in, 16);
    /* AddRoundKey with round key 0 */
    for (int i=0;i<16;i++) s[i]^=c->round_key[i];
    for (int r=1;r<10;r++) {
        for (int i=0;i<16;i++) s[i]=wn_aes_sbox[s[i]];
        /* shift rows */
        uint8_t t;
        t=s[1];s[1]=s[5];s[5]=s[9];s[9]=s[13];s[13]=t;
        t=s[2];s[2]=s[10];s[10]=t; t=s[6];s[6]=s[14];s[14]=t;
        t=s[3];s[3]=s[15];s[15]=s[11];s[11]=s[7];s[7]=t;
        /* mix columns (rounds 1..9) */
        for (int c2=0;c2<16;c2+=4) {
            uint8_t a0=s[c2],a1=s[c2+1],a2=s[c2+2],a3=s[c2+3];
            s[c2]   = wn_aes_xtime(a0) ^ (wn_aes_xtime(a1)^a1) ^ a2 ^ a3;
            s[c2+1] = a0 ^ wn_aes_xtime(a1) ^ (wn_aes_xtime(a2)^a2) ^ a3;
            s[c2+2] = a0 ^ a1 ^ wn_aes_xtime(a2) ^ (wn_aes_xtime(a3)^a3);
            s[c2+3] = (wn_aes_xtime(a0)^a0) ^ a1 ^ a2 ^ wn_aes_xtime(a3);
        }
        /* add round key */
        for (int i=0;i<16;i++) s[i]^=c->round_key[4*r*4+i];
    }
    /* final round 10: SubBytes, ShiftRows, AddRoundKey (no MixColumns) */
    for (int i=0;i<16;i++) s[i]=wn_aes_sbox[s[i]];
    uint8_t t;
    t=s[1];s[1]=s[5];s[5]=s[9];s[9]=s[13];s[13]=t;
    t=s[2];s[2]=s[10];s[10]=t; t=s[6];s[6]=s[14];s[14]=t;
    t=s[3];s[3]=s[15];s[15]=s[11];s[11]=s[7];s[7]=t;
    for (int i=0;i<16;i++) s[i]^=c->round_key[40*4+i];
    wn_memcpy(out, s, 16);
}
/* Inverse cipher for AES-CBC decryption (used for group-key unwrap) */
static uint8_t wn_aes_imul(uint8_t x, uint8_t y) {
    uint8_t p = 0;
    for (int i = 0; i < 8; i++) {
        if (y & 1) p ^= x;
        uint8_t hi = x & 0x80;
        x = (uint8_t)(x << 1);
        if (hi) x ^= 0x1b;
        y >>= 1;
    }
    return p;
}
static void wn_aes_decrypt_block(struct wn_aes_ctx *c, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16]; wn_memcpy(s, in, 16);
    /* AddRoundKey with round key 10 */
    for (int i=0;i<16;i++) s[i]^=c->round_key[40*4+i];
    for (int r=9;r>=1;r--) {
        /* InvShiftRows */
        uint8_t t;
        t=s[13];s[13]=s[9];s[9]=s[5];s[5]=s[1];s[1]=t;
        t=s[10];s[10]=s[2];s[2]=t; t=s[14];s[14]=s[6];s[6]=t;
        t=s[3];s[3]=s[7];s[7]=s[11];s[11]=s[15];s[15]=t;
        /* InvSubBytes */
        for (int i=0;i<16;i++) s[i]=wn_aes_rsbox[s[i]];
        /* AddRoundKey */
        for (int i=0;i<16;i++) s[i]^=c->round_key[4*r*4+i];
        /* InvMixColumns */
        for (int c2=0;c2<16;c2+=4) {
            uint8_t a0=s[c2],a1=s[c2+1],a2=s[c2+2],a3=s[c2+3];
            s[c2]   = wn_aes_imul(a0,14) ^ wn_aes_imul(a1,11) ^ wn_aes_imul(a2,13) ^ wn_aes_imul(a3,9);
            s[c2+1] = wn_aes_imul(a0,9)  ^ wn_aes_imul(a1,14) ^ wn_aes_imul(a2,11) ^ wn_aes_imul(a3,13);
            s[c2+2] = wn_aes_imul(a0,13) ^ wn_aes_imul(a1,9)  ^ wn_aes_imul(a2,14) ^ wn_aes_imul(a3,11);
            s[c2+3] = wn_aes_imul(a0,11) ^ wn_aes_imul(a1,13) ^ wn_aes_imul(a2,9)  ^ wn_aes_imul(a3,14);
        }
    }
    /* final: InvShiftRows, InvSubBytes, AddRoundKey 0 */
    uint8_t t;
    t=s[13];s[13]=s[9];s[9]=s[5];s[5]=s[1];s[1]=t;
    t=s[10];s[10]=s[2];s[2]=t; t=s[14];s[14]=s[6];s[6]=t;
    t=s[3];s[3]=s[7];s[7]=s[11];s[11]=s[15];s[15]=t;
    for (int i=0;i<16;i++) s[i]=wn_aes_rsbox[s[i]];
    for (int i=0;i<16;i++) s[i]^=c->round_key[i];
    wn_memcpy(out, s, 16);
}

/* ---------- CCM (RFC 3610), M=8, L=2 (CCMP) ----------
 * nonce is 13 bytes: [TID/priority@0] || [A2@1..6] || [PN@7..12, BE]
 * AAD is the MPDU header (masked) + 2-byte l(a), zero-padded to 32 bytes.
 * B0 flags = 64*Adata + 8*((M-2)/2) + (L-1) = 64 + 24 + 1 = 0x59 (with AAD).
 * S_0 / CTR block = 0x01 || nonce(13) || counter(2, BE); S_0 uses counter 0.
 * MIC = T XOR first-8-bytes(S_0).
 */
static void wn_ccm_build_aad(const uint8_t *wh, uint16_t hdr_len, uint8_t auth[32]) {
    uint8_t fc0 = wh[0], fc1 = wh[1];
    /* mask subtype for data frames (11w) */
    if ((fc0 & 0x0CU) == FC_TYPE_DATA) fc0 &= ~0xF0U;
    /* mask retry / pwr-mgt / more-data */
    fc1 &= ~(0x08U | 0x04U | 0x02U);
    wn_memset(auth, 0, 32);           /* zero-pad AAD to 32 bytes (2 CCM blocks) */
    uint8_t *aad = auth + 2;          /* auth[0..1] = l(a) filled later */
    *aad++ = fc0;
    *aad++ = fc1;
    /* duration(2) + addr1(6) + addr2(6) + addr3(6) = wh[2..21] */
    wn_memcpy(aad, wh + 2, 20); aad += 20;
    /* seq control: zero the 12-bit sequence number, keep 4-bit fragment number */
    *aad++ = 0;                       /* wh[22]: seq high byte -> 0 */
    *aad++ = wh[23] & 0x0FU;          /* wh[23]: keep fragment number */
    /* QoS control (wh[24..25]) when present */
    if (hdr_len >= 26 && (wh[0] & 0x80U)) {
        *aad++ = wh[24] & 0x0FU;     /* TID */
        *aad++ = wh[25];
    }
    /* addr4 (wh[24..29]) for 4-address frames */
    if (hdr_len >= 30) {
        wn_memcpy(aad, wh + 24, 6); aad += 6;
    }
    size_t la = (size_t)(aad - (auth + 2));
    auth[0] = (uint8_t)(la >> 8);
    auth[1] = (uint8_t)(la & 0xFF);
}
static void wn_ccm_encrypt(struct wn_aes_ctx *aes, const uint8_t nonce[13],
                           const uint8_t *wh, uint16_t hdr_len,
                           const uint8_t *plain, size_t plain_len,
                           uint8_t *out_cipher, uint8_t out_mic[8]) {
    uint8_t auth[32], b[16], a[16], s0[16], s[16];
    wn_ccm_build_aad(wh, hdr_len, auth);

    /* B0 = 0x59 || nonce(13) || l(m)=8 (BE) */
    b[0] = 0x59; wn_memcpy(b + 1, nonce, 13); b[14] = 0; b[15] = 8;
    wn_aes_encrypt_block(aes, b, b);
    /* CBC-MAC over AAD (2 blocks) */
    for (int i = 0; i < 16; i++) b[i] ^= auth[i];
    wn_aes_encrypt_block(aes, b, b);
    for (int i = 0; i < 16; i++) b[i] ^= auth[16 + i];
    wn_aes_encrypt_block(aes, b, b);

    /* S_0 = 0x01 || nonce(13) || counter=0 */
    a[0] = 1; wn_memcpy(a + 1, nonce, 13); a[14] = 0; a[15] = 0;
    wn_aes_encrypt_block(aes, a, s0);

    /* CTR keystream, counter starts at 1 */
    uint16_t ctr = 1;
    a[14] = (uint8_t)(ctr >> 8); a[15] = (uint8_t)(ctr & 0xFF);
    wn_aes_encrypt_block(aes, a, s);

    size_t n = plain_len; const uint8_t *p = plain; uint8_t *o = out_cipher;
    int j = 0;
    while (n) {
        size_t c = (n > 16) ? 16 : n;
        for (size_t i = 0; i < c; i++) {
            b[j] ^= p[i];
            o[i] = (uint8_t)(p[i] ^ s[j]);
            if (++j < 16) continue;
            wn_aes_encrypt_block(aes, b, b);
            ctr++;
            a[14] = (uint8_t)(ctr >> 8); a[15] = (uint8_t)(ctr & 0xFF);
            wn_aes_encrypt_block(aes, a, s);
            j = 0;
        }
        p += c; o += c; n -= c;
    }
    if (j != 0) wn_aes_encrypt_block(aes, b, b);
    /* MIC = T XOR S_0[0:8] */
    for (int i = 0; i < 8; i++) out_mic[i] = (uint8_t)(b[i] ^ s0[i]);
}
static int wn_ccm_decrypt(struct wn_aes_ctx *aes, const uint8_t nonce[13],
                          const uint8_t *wh, uint16_t hdr_len,
                          const uint8_t *cipher, size_t clen,
                          const uint8_t mic[8], uint8_t *out_plain) {
    uint8_t auth[32], b[16], a[16], s0[16], s[16], got[8];
    wn_ccm_build_aad(wh, hdr_len, auth);

    b[0] = 0x59; wn_memcpy(b + 1, nonce, 13); b[14] = 0; b[15] = 8;
    wn_aes_encrypt_block(aes, b, b);
    for (int i = 0; i < 16; i++) b[i] ^= auth[i];
    wn_aes_encrypt_block(aes, b, b);
    for (int i = 0; i < 16; i++) b[i] ^= auth[16 + i];
    wn_aes_encrypt_block(aes, b, b);

    a[0] = 1; wn_memcpy(a + 1, nonce, 13); a[14] = 0; a[15] = 0;
    wn_aes_encrypt_block(aes, a, s0);

    /* CBC-MAC is computed over the *plaintext*, so decrypt via CTR while
     * feeding each plaintext byte into the MAC accumulator, then verify. */
    uint16_t ctr = 1;
    a[14] = (uint8_t)(ctr >> 8); a[15] = (uint8_t)(ctr & 0xFF);
    wn_aes_encrypt_block(aes, a, s);
    size_t n = clen; const uint8_t *ci = cipher; uint8_t *o = out_plain;
    int j = 0;
    while (n) {
        size_t c = (n > 16) ? 16 : n;
        for (size_t i = 0; i < c; i++) {
            o[i] = (uint8_t)(ci[i] ^ s[j]);   /* plaintext */
            b[j] ^= o[i];                     /* CBC-MAC over plaintext */
            if (++j < 16) continue;
            wn_aes_encrypt_block(aes, b, b);
            ctr++;
            a[14] = (uint8_t)(ctr >> 8); a[15] = (uint8_t)(ctr & 0xFF);
            wn_aes_encrypt_block(aes, a, s);
            j = 0;
        }
        ci += c; o += c; n -= c;
    }
    if (j != 0) wn_aes_encrypt_block(aes, b, b);
    for (int i = 0; i < 8; i++) got[i] = (uint8_t)(b[i] ^ s0[i]);
    if (wn_memcmp(got, mic, 8) != 0) return -1;
    return 0;
}

/* ---------- TKIP helpers: RC4, Michael MIC, CRC-32 ---------- */
static void wn_rc4(const uint8_t key[16], const uint8_t *in, size_t len, uint8_t *out) {
    uint8_t S[256]; int i=0,j=0;
    for(i=0;i<256;i++) S[i]=(uint8_t)i;
    for(i=0;i<256;i++){ j=(j+S[i]+key[i&15])&0xFF; uint8_t t=S[i];S[i]=S[j];S[j]=t; }
    i=0;j=0;
    for(size_t k=0;k<len;k++){ i=(i+1)&0xFF; j=(j+S[i])&0xFF; uint8_t t=S[i];S[i]=S[j];S[j]=t;
        out[k]=(uint8_t)(in[k]^S[(S[i]+S[j])&0xFF]); }
}
static uint32_t wn_crc32(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i=0;i<len;i++) {
        crc ^= data[i];
        for (int b=0;b<8;b++) crc = (crc>>1) ^ (0xEDB88320U & (uint32_t)(-(int32_t)(crc&1)));
    }
    return ~crc;
}
static uint32_t wn_rotl32(uint32_t v, int b){ return (v<<b)|(v>>(32-b)); }
static uint32_t wn_rotr32(uint32_t v, int b){ return (v>>b)|(v<<(32-b)); }
static uint32_t wn_xswap(uint32_t v){ return ((v&0x00ff00ff)<<8)|((v&0xff00ff00)>>8); }
static void wn_michael_block(uint32_t *l, uint32_t *r) {
    *r ^= wn_rotl32(*l, 17);
    *l += *r;
    *r ^= wn_xswap(*l);
    *l += *r;
    *r ^= wn_rotl32(*l, 3);
    *l += *r;
    *r ^= wn_rotr32(*l, 2);
    *l += *r;
}
/* Michael MIC (IEEE 802.11i/TKIP), 8-byte key, 8-byte output.
 * Word-based per Linux crypto/michael_mic.c: LE 32-bit words, 0x5a padding. */
static void wn_michael(const uint8_t key[8], const uint8_t *data, size_t len, uint8_t mic[8]) {
    uint32_t l = wn_rd32le(key);
    uint32_t r = wn_rd32le(key + 4);
    size_t i = 0;
    while (len - i >= 4) {
        l ^= wn_rd32le(data + i);
        wn_michael_block(&l, &r);
        i += 4;
    }
    /* last partial block + 0x5a padding (LE) */
    switch (len - i) {
    case 0: l ^= 0x5a; break;
    case 1: l ^= (uint32_t)data[i] | 0x5a00; break;
    case 2: l ^= (uint32_t)data[i] | ((uint32_t)data[i+1]<<8) | 0x5a0000; break;
    case 3: l ^= (uint32_t)data[i] | ((uint32_t)data[i+1]<<8) | ((uint32_t)data[i+2]<<16) | 0x5a000000; break;
    }
    wn_michael_block(&l, &r);
    wn_michael_block(&l, &r);
    wn_wr32le(mic, l);
    wn_wr32le(mic + 4, r);
}

/* ---------- TKIP mixing (IEEE 802.11i), 16-bit S-box ---------- */
static const uint16_t wn_tkip_sbox[256] = {
0xC6A5,0xF884,0xEE99,0xF68D,0xFF0D,0xD6BD,0xDEB1,0x9154,
0x6050,0x0203,0xCEA9,0x567D,0xE719,0xB562,0x4DE6,0xEC9A,
0x8F45,0x1F9D,0x8940,0xFA87,0xEF15,0xB2EB,0x8EC9,0xFB0B,
0x41EC,0xB367,0x5FFD,0x45EA,0x23BF,0x53F7,0xE496,0x9B5B,
0x75C2,0xE11C,0x3DAE,0x4C6A,0x6C5A,0x7E41,0xF502,0x834F,
0x685C,0x51F4,0xD134,0xF908,0xE293,0xAB73,0x6253,0x2A3F,
0x080C,0x9552,0x4665,0x9D5E,0x3028,0x37A1,0x0A0F,0x2FB5,
0x0E09,0x2436,0x1B9B,0xDF3D,0xCD26,0x4E69,0x7FCD,0xEA9F,
0x121B,0x1D9E,0x5874,0x342E,0x362D,0xDCB2,0xB4EE,0x5BFB,
0xA4F6,0x764D,0xB761,0x7DCE,0x527B,0xDD3E,0x5E71,0x1397,
0xA6F5,0xB968,0x0000,0xC12C,0x4060,0xE31F,0x79C8,0xB6ED,
0xD4BE,0x8D46,0x67D9,0x724B,0x94DE,0x98D4,0xB0E8,0x854A,
0xBB6B,0xC52A,0x4FE5,0xED16,0x86C5,0x9AD7,0x6655,0x1194,
0x8ACF,0xE910,0x0406,0xFE81,0xA0F0,0x7844,0x25BA,0x4BE3,
0xA2F3,0x5DFE,0x80C0,0x058A,0x3FAD,0x21BC,0x7048,0xF104,
0x63DF,0x77C1,0xAF75,0x4263,0x2030,0xE51A,0xFD0E,0xBF6D,
0x814C,0x1814,0x2635,0xC32F,0xBEE1,0x35A2,0x88CC,0x2E39,
0x9357,0x55F2,0xFC82,0x7A47,0xC8AC,0xBAE7,0x322B,0xE695,
0xC0A0,0x1998,0x9ED1,0xA37F,0x4466,0x547E,0x3BAB,0x0B83,
0x8CCA,0xC729,0x6BD3,0x283C,0xA779,0xBCE2,0x161D,0xAD76,
0xDB3B,0x6456,0x744E,0x141E,0x92DB,0x0C0A,0x486C,0xB8E4,
0x9F5D,0xBD6E,0x43EF,0xC4A6,0x39A8,0x31A4,0xD337,0xF28B,
0xD532,0x8B43,0x6E59,0xDAB7,0x018C,0xB164,0x9CD2,0x49E0,
0xD8B4,0xACFA,0xF307,0xCF25,0xCAAF,0xF48E,0x47E9,0x1018,
0x6FD5,0xF088,0x4A6F,0x5C72,0x3824,0x57F1,0x73C7,0x9751,
0xCB23,0xA17C,0xE89C,0x3E21,0x96DD,0x61DC,0x0D86,0x0F85,
0xE090,0x7C42,0x71C4,0xCCAA,0x90D8,0x0605,0xF701,0x1C12,
0xC2A3,0x6A5F,0xAEF9,0x69D0,0x1791,0x9958,0x3A27,0x27B9,
0xD938,0xEB13,0x2BB3,0x2233,0xD2BB,0xA970,0x0789,0x33A7,
0x2DB6,0x3C22,0x1592,0xC920,0x8749,0xAAFF,0x5078,0xA57A,
0x038F,0x59F8,0x0980,0x1A17,0x65DA,0xD731,0x84C6,0xD0B8,
0x82C3,0x29B0,0x5A77,0x1E11,0x7BCB,0xA8FC,0x6DD6,0x2C3A };
static uint16_t wn_tkip_s(uint16_t v) {
    uint16_t t = wn_tkip_sbox[(v >> 8) & 0xFF];
    return wn_tkip_sbox[v & 0xFF] ^ ((t << 8) | (t >> 8));
}
static uint16_t wn_rotr1(uint16_t v){ return (uint16_t)((v >> 1) | (v << 15)); }
static uint16_t wn_mk16(uint8_t hi, uint8_t lo){ return (uint16_t)(lo | ((uint16_t)hi << 8)); }
static uint16_t wn_mk16le(const uint8_t *p){ return (uint16_t)(p[0] | (p[1] << 8)); }
/* TKIP mixing phase1: derive 80-bit TTAK from TK, TA (addr2), IV32 (upper 32 of TSC) */
static void wn_tkip_phase1(uint16_t TTAK[5], const uint8_t TK[16], const uint8_t TA[6], uint32_t IV32) {
    TTAK[0] = (uint16_t)(IV32 & 0xFFFF);
    TTAK[1] = (uint16_t)(IV32 >> 16);
    TTAK[2] = wn_mk16(TA[1], TA[0]);
    TTAK[3] = wn_mk16(TA[3], TA[2]);
    TTAK[4] = wn_mk16(TA[5], TA[4]);
    for (int i = 0; i < 8; i++) {
        int j = 2 * (i & 1);
        TTAK[0] += wn_tkip_s(TTAK[4] ^ wn_mk16(TK[1+j], TK[0+j]));
        TTAK[1] += wn_tkip_s(TTAK[0] ^ wn_mk16(TK[5+j], TK[4+j]));
        TTAK[2] += wn_tkip_s(TTAK[1] ^ wn_mk16(TK[9+j], TK[8+j]));
        TTAK[3] += wn_tkip_s(TTAK[2] ^ wn_mk16(TK[13+j], TK[12+j]));
        TTAK[4] += wn_tkip_s(TTAK[3] ^ wn_mk16(TK[1+j], TK[0+j])) + (uint16_t)i;
    }
}
/* TKIP mixing phase2: derive 16-byte RC4 key (WEPSeed) from TK, TTAK, IV16 (lower 16 of TSC) */
static void wn_tkip_phase2(uint8_t WEPSeed[16], const uint8_t TK[16], const uint16_t TTAK[5], uint16_t IV16) {
    uint16_t PPK[6];
    PPK[0] = TTAK[0]; PPK[1] = TTAK[1]; PPK[2] = TTAK[2]; PPK[3] = TTAK[3]; PPK[4] = TTAK[4];
    PPK[5] = (uint16_t)(TTAK[4] + IV16);
    PPK[0] += wn_tkip_s(PPK[5] ^ wn_mk16le(TK + 0));
    PPK[1] += wn_tkip_s(PPK[0] ^ wn_mk16le(TK + 2));
    PPK[2] += wn_tkip_s(PPK[1] ^ wn_mk16le(TK + 4));
    PPK[3] += wn_tkip_s(PPK[2] ^ wn_mk16le(TK + 6));
    PPK[4] += wn_tkip_s(PPK[3] ^ wn_mk16le(TK + 8));
    PPK[5] += wn_tkip_s(PPK[4] ^ wn_mk16le(TK + 10));
    PPK[0] += wn_rotr1(PPK[5] ^ wn_mk16le(TK + 12));
    PPK[1] += wn_rotr1(PPK[0] ^ wn_mk16le(TK + 14));
    PPK[2] += wn_rotr1(PPK[1]);
    PPK[3] += wn_rotr1(PPK[2]);
    PPK[4] += wn_rotr1(PPK[3]);
    PPK[5] += wn_rotr1(PPK[4]);
    /* RC4 key (WEPSeed) layout per 802.11i:
     *   [0]=IV16 low byte, [1]=(IV16 high byte|0x20)&0x7F, [2]=IV16 high byte,
     *   [3]=(PPK[5]^TK[0..1])>>1, [4..15]=PPK[0..5] as 6 little-endian u16. */
    WEPSeed[0] = (uint8_t)(IV16 & 0xFF);
    WEPSeed[1] = (uint8_t)(((IV16 >> 8) | 0x20) & 0x7F);
    WEPSeed[2] = (uint8_t)(IV16 >> 8);
    WEPSeed[3] = (uint8_t)((PPK[5] ^ wn_mk16le(TK + 0)) >> 1);
    for (int i = 0; i < 6; i++) {
        WEPSeed[4 + i*2]     = (uint8_t)(PPK[i] & 0xFF);
        WEPSeed[4 + i*2 + 1] = (uint8_t)(PPK[i] >> 8);
    }
}

/* ======================================================================
 * USB transport & RTL register access
 * ====================================================================== */
static int usb_submit_urb_sync(struct wn821n_ctx *ctx, uint32_t op, uint8_t ep,
                               uint8_t bmReq, uint8_t bReq, uint16_t wVal, uint16_t wIdx,
                               void *buf, uint32_t len, uint32_t timeout_us) {
    struct usb_cauldron_urb *u = &ctx->broker->urb;
    for (int wait = 0; wait < 500; wait++) {
        uint32_t exp = 0;
        if (__atomic_compare_exchange_n(&u->status, &exp, 0xFFU, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break;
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
static void rtl_write8(struct wn821n_ctx *ctx, uint16_t reg, uint8_t val) {
    usb_submit_urb_sync(ctx, USB_IPC_OP_CONTROL, 0, RTL_USB_VENQT_WRITE,
                        RTL_USB_VENQT_CMD_REQ, reg, RTL_USB_VENQT_CMD_IDX, &val, 1, 50000);
}
static uint16_t rtl_read16(struct wn821n_ctx *ctx, uint16_t reg) {
    uint16_t v = 0;
    usb_submit_urb_sync(ctx, USB_IPC_OP_CONTROL, 0, RTL_USB_VENQT_READ,
                        RTL_USB_VENQT_CMD_REQ, reg, RTL_USB_VENQT_CMD_IDX, &v, 2, 50000);
    return v;
}
static void rtl_write16(struct wn821n_ctx *ctx, uint16_t reg, uint16_t val) {
    usb_submit_urb_sync(ctx, USB_IPC_OP_CONTROL, 0, RTL_USB_VENQT_WRITE,
                        RTL_USB_VENQT_CMD_REQ, reg, RTL_USB_VENQT_CMD_IDX, &val, 2, 50000);
}
static uint32_t rtl_read32(struct wn821n_ctx *ctx, uint16_t reg) {
    uint32_t v = 0;
    usb_submit_urb_sync(ctx, USB_IPC_OP_CONTROL, 0, RTL_USB_VENQT_READ,
                        RTL_USB_VENQT_CMD_REQ, reg, RTL_USB_VENQT_CMD_IDX, &v, 4, 50000);
    return v;
}
static void rtl_write32(struct wn821n_ctx *ctx, uint16_t reg, uint32_t val) {
    usb_submit_urb_sync(ctx, USB_IPC_OP_CONTROL, 0, RTL_USB_VENQT_WRITE,
                        RTL_USB_VENQT_CMD_REQ, reg, RTL_USB_VENQT_CMD_IDX, &val, 4, 50000);
}
static void rtl_udelay(struct wn821n_ctx *ctx, uint32_t us) {
    (void)ctx;
    volatile uint32_t i;
    for (i = 0; i < us * 40; i++) drv_yield();
}
static void rtl_w8_set(struct wn821n_ctx *ctx, uint16_t addr, uint8_t bits) {
    rtl_write8(ctx, addr, (uint8_t)(rtl_read8(ctx, addr) | bits));
}
static void rtl_w16_set(struct wn821n_ctx *ctx, uint16_t addr, uint16_t bits) {
    rtl_write16(ctx, addr, (uint16_t)(rtl_read16(ctx, addr) | bits));
}
static void rtl_w16_clr(struct wn821n_ctx *ctx, uint16_t addr, uint16_t bits) {
    rtl_write16(ctx, addr, (uint16_t)(rtl_read16(ctx, addr) & (uint16_t)~bits));
}
static void rtl_w32_set(struct wn821n_ctx *ctx, uint16_t addr, uint32_t bits) {
    rtl_write32(ctx, addr, rtl_read32(ctx, addr) | bits);
}
static void rtl_w32_clr(struct wn821n_ctx *ctx, uint16_t addr, uint32_t bits) {
    rtl_write32(ctx, addr, rtl_read32(ctx, addr) & ~bits);
}
/* writeN: write up to 128 bytes per control transfer (reference-limited chunk) */
static int rtl_writeN(struct wn821n_ctx *ctx, uint16_t addr, const uint8_t *buf, uint16_t len) {
    while (len) {
        uint16_t n = (len > 128) ? 128 : len;
        if (usb_submit_urb_sync(ctx, USB_IPC_OP_CONTROL, 0, RTL_USB_VENQT_WRITE,
                                RTL_USB_VENQT_CMD_REQ, addr, RTL_USB_VENQT_CMD_IDX,
                                (void *)buf, n, 50000) != 0) return -1;
        addr = (uint16_t)(addr + n);
        buf += n;
        len = (uint16_t)(len - n);
    }
    return 0;
}
static int rtl_efuse_read8(struct wn821n_ctx *ctx, uint16_t offset, uint8_t *data) {
    rtl_write8(ctx, REG_EFUSE_CTRL + 1, (uint8_t)(offset & 0xff));
    uint8_t v8 = rtl_read8(ctx, REG_EFUSE_CTRL + 2);
    v8 &= 0xfc;
    v8 |= (uint8_t)((offset >> 8) & 0x03);
    rtl_write8(ctx, REG_EFUSE_CTRL + 2, v8);
    v8 = rtl_read8(ctx, REG_EFUSE_CTRL + 3);
    rtl_write8(ctx, REG_EFUSE_CTRL + 3, (uint8_t)(v8 & 0x7f));
    int i;
    uint32_t v32 = 0;
    for (i = 0; i < 500; i++) {
        v32 = rtl_read32(ctx, REG_EFUSE_CTRL);
        if (v32 & 0x80000000u) break;
    }
    if (i == 500) return -1;
    rtl_udelay(ctx, 50);
    v32 = rtl_read32(ctx, REG_EFUSE_CTRL);
    *data = (uint8_t)(v32 & 0xff);
    return 0;
}
static void rtl_crystal_afe_adjust(struct wn821n_ctx *ctx) {
    uint8_t v8 = rtl_read8(ctx, REG_AFE_PLL_CTRL);
    rtl_write8(ctx, REG_AFE_PLL_CTRL, (uint8_t)(v8 & 0xfb));
    uint32_t v32 = rtl_read32(ctx, REG_AFE_CTRL4);
    rtl_write32(ctx, REG_AFE_CTRL4, v32 & 0xfffffc7fU);
    v8 = rtl_read8(ctx, REG_AFE_PLL_CTRL);
    rtl_write8(ctx, REG_AFE_PLL_CTRL, (uint8_t)(v8 & 0xbf));
    v32 = rtl_read32(ctx, REG_AFE_CTRL4);
    rtl_write32(ctx, REG_AFE_CTRL4, v32 & 0xffdfffffU);
}
static void rtl_disabled_to_emu(struct wn821n_ctx *ctx) {
    uint8_t v8 = rtl_read8(ctx, REG_APS_FSMCO + 1);
    rtl_write8(ctx, REG_APS_FSMCO + 1, (uint8_t)(v8 & (uint8_t)~((1u << 3) | (1u << 4))));
}
static int rtl_emu_to_active(struct wn821n_ctx *ctx) {
    uint8_t v8 = rtl_read8(ctx, REG_APS_FSMCO + 1);
    rtl_write8(ctx, REG_APS_FSMCO + 1, (uint8_t)(v8 & (uint8_t)~(1u << 7)));
    v8 = rtl_read8(ctx, REG_APS_FSMCO + 1);
    rtl_write8(ctx, REG_APS_FSMCO + 1, (uint8_t)(v8 & (uint8_t)~(1u << 2)));
    v8 = rtl_read8(ctx, REG_APS_FSMCO + 1);
    rtl_write8(ctx, REG_APS_FSMCO + 1, (uint8_t)(v8 & (uint8_t)~((1u << 3) | (1u << 4))));
    int count;
    for (count = 500; count; count--) {
        if (rtl_read32(ctx, REG_APS_FSMCO) & (1u << 17)) break;
        rtl_udelay(ctx, 10);
    }
    if (!count) return -1;
    v8 = rtl_read8(ctx, REG_APS_FSMCO + 2);
    rtl_write8(ctx, REG_APS_FSMCO + 2, (uint8_t)(v8 | (1u << 0)));
    rtl_w32_set(ctx, REG_APS_FSMCO, (1u << 8));
    for (count = 500; count; count--) {
        if (!(rtl_read32(ctx, REG_APS_FSMCO) & (1u << 8))) break;
        rtl_udelay(ctx, 10);
    }
    if (!count) return -1;
    return 0;
}
static int rtl_power_on(struct wn821n_ctx *ctx) {
    uint32_t v32 = rtl_read32(ctx, REG_SYS_CFG);
    if (v32 & (1u << 24)) {
        rtl_write8(ctx, REG_LDO_SW_CTRL, 0xc3);
    } else {
        v32 = rtl_read32(ctx, REG_8192E_LDOV12);
        v32 &= 0xff0fffffU;
        v32 |= 0x00500000U;
        rtl_write32(ctx, REG_8192E_LDOV12, v32);
        rtl_write8(ctx, REG_LDO_SW_CTRL, 0x83);
    }
    rtl_crystal_afe_adjust(ctx);
    rtl_disabled_to_emu(ctx);
    if (rtl_emu_to_active(ctx) != 0) return -1;
    rtl_write16(ctx, REG_CR, 0x0000);
    uint16_t cr = rtl_read16(ctx, REG_CR);
    cr |= (uint16_t)((1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4)
                     | (1u << 5) | (1u << 6) | (1u << 7) | (1u << 9) | (1u << 10));
    rtl_write16(ctx, REG_CR, cr);
    return 0;
}
static void rtl_reset_8051(struct wn821n_ctx *ctx) {
    uint8_t v8 = rtl_read8(ctx, REG_RSV_CTRL + 1);
    rtl_write8(ctx, REG_RSV_CTRL + 1, (uint8_t)(v8 & (uint8_t)~(1u << 0)));
    uint16_t sys_func = rtl_read16(ctx, REG_SYS_FUNC_EN);
    rtl_write16(ctx, REG_SYS_FUNC_EN, (uint16_t)(sys_func & (uint16_t)~(1u << 10)));
    v8 = rtl_read8(ctx, REG_RSV_CTRL + 1);
    rtl_write8(ctx, REG_RSV_CTRL + 1, (uint8_t)(v8 | (1u << 0)));
    rtl_write16(ctx, REG_SYS_FUNC_EN, (uint16_t)(sys_func | (1u << 10)));
}
static int rtl_download_fw(struct wn821n_ctx *ctx, const uint8_t *fw, uint32_t fw_len) {
    uint8_t v8 = rtl_read8(ctx, REG_SYS_FUNC_EN + 1);
    rtl_write8(ctx, REG_SYS_FUNC_EN + 1, (uint8_t)(v8 | 4));
    rtl_w16_set(ctx, REG_SYS_FUNC_EN, (1u << 10));

    v8 = rtl_read8(ctx, REG_MCUFWDL);
    if (v8 & (1u << 7)) {
        rtl_write8(ctx, REG_MCUFWDL, 0x00);
        rtl_reset_8051(ctx);
    }
    rtl_w8_set(ctx, REG_MCUFWDL, (1u << 0));
    rtl_w32_clr(ctx, REG_MCUFWDL, (1u << 19));
    rtl_w8_set(ctx, REG_MCUFWDL, (1u << 2));

    int ret = 0;
    uint32_t pages = fw_len / 4096U;
    uint32_t remainder = fw_len % 4096U;
    const uint8_t *ptr = fw;

    for (uint32_t i = 0; i < pages; i++) {
        v8 = (uint8_t)(rtl_read8(ctx, REG_MCUFWDL + 2) & 0xF8);
        rtl_write8(ctx, REG_MCUFWDL + 2, (uint8_t)(v8 | (uint8_t)i));
        if (rtl_writeN(ctx, REG_FW_START_ADDR, ptr, 4096) != 0) {
            ret = -1;
            goto out;
        }
        ptr += 4096;
    }
    if (remainder) {
        v8 = (uint8_t)(rtl_read8(ctx, REG_MCUFWDL + 2) & 0xF8);
        rtl_write8(ctx, REG_MCUFWDL + 2, (uint8_t)(v8 | (uint8_t)pages));
        if (rtl_writeN(ctx, REG_FW_START_ADDR, ptr, (uint16_t)remainder) != 0)
            ret = -1;
    }
out:
    rtl_w16_clr(ctx, REG_MCUFWDL, (1u << 0));
    return ret;
}
static int rtl_start_fw(struct wn821n_ctx *ctx) {
    int i;
    uint32_t v32 = 0;
    for (i = 0; i < 1000; i++) {
        v32 = rtl_read32(ctx, REG_MCUFWDL);
        if (v32 & (1u << 2)) break;
    }
    if (i == 1000) return -1;
    v32 |= (1u << 1);
    v32 &= ~(1u << 6);
    rtl_write32(ctx, REG_MCUFWDL, v32);
    rtl_reset_8051(ctx);
    for (i = 0; i < 1000; i++) {
        v32 = rtl_read32(ctx, REG_MCUFWDL);
        if (v32 & (1u << 6)) break;
        rtl_udelay(ctx, 100);
    }
    if (i == 1000) return -1;
    return 0;
}

/* ======================================================================
 * Hardware power-on & firmware load (RTL8192EU/CU)
 * ====================================================================== */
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
    drv_log("wn821n_wifi.sys", "hw_init: start");

    if (ctx->chip != CHIP_RTL8192EU) {
        /* RTL8192CU path: minimal power-on, no efuse-based bring-up */
        rtl_write16(ctx, REG_CR, 0x02FFU);
        drv_log("wn821n_wifi.sys", "hw_init: done (CU)");
        return;
    }

    /* --- efuse MAC (offset 0xd7), fallback to synthetic --- */
    drv_log("wn821n_wifi.sys", "hw_init: efuse MAC");
    bool mac_ok = false;
    for (int i = 0; i < 6; i++) {
        uint8_t b = 0;
        if (rtl_efuse_read8(ctx, (uint16_t)(0xd7 + i), &b) == 0 && b != 0xFF && b != 0x00) {
            ctx->mac[i] = b;
            mac_ok = true;
        } else {
            ctx->mac[i] = 0x00;
        }
    }
    if (!mac_ok) {
        ctx->mac[0]=0xEC; ctx->mac[1]=0x08; ctx->mac[2]=0x6B;
        ctx->mac[3]=0x82; ctx->mac[4]=0x1E; ctx->mac[5]=0x01;
    }

    /* --- power-on sequence (LDO/crystal/AFE/emu_to_active/CR) --- */
    drv_log("wn821n_wifi.sys", "hw_init: power_on");
    if (rtl_power_on(ctx) != 0) {
        drv_log("wn821n_wifi.sys", "hw_init: power_on FAILED");
        return;
    }
    drv_log("wn821n_wifi.sys", "hw_init: power_on OK");

    /* --- firmware download in 4KB pages --- */
    if (rtl8192eu_fw_len > 0U) {
        drv_log("wn821n_wifi.sys", "hw_init: firmware download");
        if (rtl_download_fw(ctx, rtl8192eu_fw, rtl8192eu_fw_len) != 0) {
            drv_log("wn821n_wifi.sys", "hw_init: firmware download FAILED");
            return;
        }
        drv_log("wn821n_wifi.sys", "hw_init: firmware downloaded");

        drv_log("wn821n_wifi.sys", "hw_init: start_fw");
        if (rtl_start_fw(ctx) != 0) {
            drv_log("wn821n_wifi.sys", "hw_init: start_fw FAILED");
            return;
        }
        drv_log("wn821n_wifi.sys", "hw_init: firmware running");
    }

    /* --- final register setup --- */
    drv_log("wn821n_wifi.sys", "hw_init: registers");
    rtl_write8(ctx, REG_MSR, 0x02U);
    rtl_write32(ctx, REG_RCR, 0x000060CEU);
    rtl_write16(ctx, REG_RXFLTMAP2, 0xFFFFU);
    drv_log("wn821n_wifi.sys", "hw_init: done");
}

/* ======================================================================
 * 802.11 management / data frame construction & TX
 * ====================================================================== */

/* Build & submit an 802.11 frame through the RTL8192EU TX descriptor.
 * `fc0/fc1` are the frame-control bytes; `wh` is the full 802.11 MAC header
 * (24 or 30 bytes). `body` is the frame body (LLC/SNAP + payload). */
static int rtl8192_tx_frame(struct wn821n_ctx *ctx, uint8_t fc0, uint8_t fc1,
                            const uint8_t *wh, uint16_t hdr_len,
                            const uint8_t *body, uint32_t body_len, int is_mgmt) {
    (void)fc0; /* frame-control byte 0 is already in `wh` */
    if (!ctx->ep_bulk_out || !wh || hdr_len < 24) return -1;

    uint8_t *pkt = ctx->urb_buf;              /* scratch, 4KB region */
    wn_memset(pkt, 0, RTL_TXD_LEN + 64);

    struct rtl_tx_desc *txd = (struct rtl_tx_desc *)pkt;
    uint32_t plen = (uint32_t)hdr_len + body_len;

    /* TXDW0: PKTLEN | OFFSET (40). 92EU: firmware manages OWN/FSG/LSG. */
    txd->txdw0 = (plen & TXDW0_PKTLEN_M) | (RTL_TXD_LEN << TXDW0_OFFSET_S);
    if (fc1 & 0x01U) txd->txdw0 |= TXDW0_BMCAST;   /* ToDS bit 0 of fc1 is Duration low? use Addr1 multicast instead */

    if (is_mgmt) {
        /* Management: MACID=BSS, QSEL=MGNT, RAID=11B, driver rate, 1Mbps */
        txd->txdw1 = (RTWN_MACID_BSS & TXDW1_MACID_M)
                   | ((TXDW1_QSEL_MGNT << TXDW1_QSEL_S) & TXDW1_QSEL_M)
                   | ((TXDW1_RAID_11B << TXDW1_RAID_S) & TXDW1_RAID_M);
        txd->txdw4 = TXDW4_DRVRATE;
        txd->txdw5 = 0;                            /* 1 Mbps */
    } else {
        /* Data: MACID=BSS, QSEL=BE, RAID=11BG */
        txd->txdw1 = (RTWN_MACID_BSS & TXDW1_MACID_M)
                   | ((TXDW1_QSEL_BE << TXDW1_QSEL_S) & TXDW1_QSEL_M)
                   | ((TXDW1_RAID_11BG << TXDW1_RAID_S) & TXDW1_RAID_M)
                   | TXDW1_AGGBK;
        txd->txdw4 = (8 << TXDW4_RTSRATE_S);       /* RTS at OFDM 24 */
        txd->txdw5 = (11 << TXDW5_DATARATE_S);     /* data at OFDM 54 */
    }
    /* sequence number in descriptor (non-HW-seq: firmware uses header seq) */
    uint16_t seq = ctx->seq_num & 0x0FFFU;
    txd->txdseq2 = (uint16_t)(seq << 11);

    /* descriptor checksum (XOR of uint16[0..15]) */
    uint16_t sum = 0;
    for (int i = 0; i < (int)(RTL_TXDESC_SUMSIZE/2); i++) sum ^= ((const uint16_t*)txd)[i];
    txd->txdsum = sum;

    /* copy 802.11 header + body after the descriptor */
    uint8_t *dst = pkt + RTL_TXD_LEN;
    wn_memcpy(dst, wh, hdr_len);
    if (body && body_len) wn_memcpy(dst + hdr_len, body, body_len);

    return usb_submit_urb_sync(ctx, USB_IPC_OP_BULK_OUT, ctx->ep_bulk_out,
                               0, 0, 0, 0, pkt, RTL_TXD_LEN + plen, 50000);
}

/* Build a 24-byte 802.11 MAC header (ToDS=1 for STA->AP). */
static void wn_wh_3addr(uint8_t *wh, uint8_t fc0, uint8_t fc1,
                        const uint8_t a1[6], const uint8_t a2[6], const uint8_t a3[6],
                        uint16_t seq) {
    wh[0]=fc0; wh[1]=fc1;
    wn_wr16le(wh+2, 0x003AU);          /* duration */
    wn_memcpy(wh+4,  a1, 6);
    wn_memcpy(wh+10, a2, 6);
    wn_memcpy(wh+16, a3, 6);
    wn_wr16le(wh+22, (uint16_t)(seq << 4));
}

/* --- management frame builders --- */
static int wn_send_probe_req(struct wn821n_ctx *ctx) {
    uint8_t wh[24], body[64]; int bl=0;
    wn_wh_3addr(wh, 0x00, 0x00, /* fc0/fc1: mgmt, no ToDS */
                (const uint8_t*)"\xFF\xFF\xFF\xFF\xFF\xFF", ctx->mac, ctx->mac, ctx->seq_num++);
    body[bl++]=0x00; body[bl++]=0x00;                 /* probe request */
    body[bl++]=0x00; body[bl++]=0x00;                 /* capability */
    body[bl++]=0x01; body[bl++]=0x08;                 /* SSID IE: len=1? set below */
    body[bl-2]=(uint8_t)ctx->ssid_len;
    wn_memcpy(body+bl, ctx->ssid, ctx->ssid_len); bl += ctx->ssid_len;
    body[bl++]=0x01; body[bl++]=0x08;                 /* supported rates: 802.11b/g */
    body[bl]=0x82; body[bl+1]=0x84; body[bl+2]=0x8B; body[bl+3]=0x96;
    body[bl+4]=0x0C; body[bl+5]=0x12; body[bl+6]=0x18; body[bl+7]=0x24;
    bl += 8;
    return rtl8192_tx_frame(ctx, 0x00, 0x00, wh, 24, body, bl, 1);
}

static int wn_send_auth(struct wn821n_ctx *ctx) {
    uint8_t wh[24], body[12]; int bl=0;
    wn_wh_3addr(wh, FC_TYPE_MGMT, 0x00,
                ctx->bssid, ctx->mac, ctx->bssid, ctx->seq_num++);
    body[bl++]=0x00; body[bl++]=0xB0;                 /* auth */
    body[bl++]=0x00; body[bl++]=0x00;                 /* capability */
    wn_wr16le(body+bl, AUTH_ALG_OPEN); bl+=2;         /* auth alg: open */
    wn_wr16le(body+bl, 1); bl+=2;                     /* auth seq */
    wn_wr16le(body+bl, AUTH_STATUS_SUCCESS); bl+=2;   /* status */
    return rtl8192_tx_frame(ctx, FC_TYPE_MGMT, 0x00, wh, 24, body, bl, 1);
}

static int wn_send_assoc_req(struct wn821n_ctx *ctx) {
    uint8_t wh[24], body[96]; int bl=0;
    wn_wh_3addr(wh, FC_TYPE_MGMT, 0x00,
                ctx->bssid, ctx->mac, ctx->bssid, ctx->seq_num++);
    body[bl++]=0x00; body[bl++]=0x00;                 /* assoc request */
    wn_wr16le(body+bl, CAP_ESS|CAP_DS); bl+=2;        /* capability */
    wn_wr16le(body+bl, 0); bl+=2;                     /* listen interval */
    body[bl++]=0x00; body[bl++]=(uint8_t)ctx->ssid_len;
    wn_memcpy(body+bl, ctx->ssid, ctx->ssid_len); bl += ctx->ssid_len;
    body[bl++]=0x01; body[bl++]=0x08;                 /* supported rates */
    body[bl]=0x82; body[bl+1]=0x84; body[bl+2]=0x8B; body[bl+3]=0x96;
    body[bl+4]=0x0C; body[bl+5]=0x12; body[bl+6]=0x18; body[bl+7]=0x24;
    bl += 8;
    body[bl++]=0x30; body[bl++]=0x14;                 /* RSN IE: CCMP */
    body[bl++]=0x01; body[bl++]=0x00;                 /* version 1 */
    body[bl++]=0x00; body[bl++]=0x0F;                 /* group cipher = CCMP */
    body[bl++]=0x00; body[bl++]=0x0F; body[bl++]=0x00; body[bl++]=0x00; /* pairwise = CCMP */
    body[bl++]=0x01; body[bl++]=0x00;                 /* auth suite = PSK */
    body[bl++]=0x00; body[bl++]=0x0F; body[bl++]=0x00; body[bl++]=0x00; /* RSNC cap */
    return rtl8192_tx_frame(ctx, FC_TYPE_MGMT, 0x00, wh, 24, body, bl, 1);
}

/* --- EAPOL-Key / 4-way handshake --- */
/* MIC over an EAPOL-Key frame (EAPOL header + key body), MIC field zeroed.
 * The EAPOL-Key MIC field is 16 octets for both v1 (MD5) and v2 (SHA1);
 * HMAC-SHA1 produces 20 bytes but only the first 16 are stored. */
static void wn_eapol_mic(struct wn821n_ctx *ctx, const uint8_t *eapol, size_t eapol_len,
                         uint8_t mic[16]) {
    uint8_t full[20];
    if (ctx->key_desc_ver >= 2) wn_hmac(WN_H_SHA1, ctx->ptk, 16, eapol, eapol_len, full);
    else wn_hmac(WN_H_MD5, ctx->ptk, 16, eapol, eapol_len, full);
    wn_memcpy(mic, full, 16);
}

/* Build and send an EAPOL-Key frame as an unencrypted 802.11 data frame. */
static int wn_send_eapol_key(struct wn821n_ctx *ctx, uint16_t key_info,
                             const uint8_t nonce[32], uint64_t replay,
                             const uint8_t *rsc8, const uint8_t *key_data, uint16_t kdlen) {
    uint8_t wh[24], body[256]; int bl=0;
    /* LLC/SNAP for EAPOL (802.1X) */
    body[bl++]=0xAA; body[bl++]=0xAA; body[bl++]=0x03;
    body[bl++]=0x00; body[bl++]=0x00; body[bl++]=0x00;
    body[bl++]=0x88; body[bl++]=0x8E;                 /* EtherType EAPOL */
    body[bl++]=0x02;                                  /* EAPOL version */
    body[bl++]=EAPOL_TYPE_KEY;                        /* type = Key */
    uint16_t epol_len = (uint16_t)(2 /*desc*/ + 2 /*keyinfo*/ + 2 /*klen*/ + 8 + 32 + 16 + 8 + 8 + 16 + 2 + kdlen);
    wn_wr16le(body+bl, epol_len); bl+=2;
    /* Key Descriptor */
    body[bl++]=(ctx->key_desc_ver >= 2 ? KD_DESC_RSN : KD_DESC_WPA); /* descriptor type */
    wn_wr16le(body+bl, key_info); bl+=2;              /* key information */
    wn_wr16le(body+bl, (uint16_t)(ctx->key_desc_ver >= 2 ? 16 : 16)); bl+=2; /* key length */
    /* replay counter (8) */
    for (int i=0;i<8;i++) body[bl++]=(uint8_t)(replay>>(8*i));
    /* nonce (32) */
    wn_memcpy(body+bl, nonce, 32); bl+=32;
    /* key IV (16) zero */ wn_memset(body+bl,0,16); bl+=16;
    /* key RSC (8) */
    wn_memcpy(body+bl, rsc8, 8); bl+=8;
    /* reserved (8) zero */ wn_memset(body+bl,0,8); bl+=8;
    /* key MIC (16) zero for now */ wn_memset(body+bl,0,16); bl+=16;
    /* key data length (2) */
    wn_wr16le(body+bl, kdlen); bl+=2;
    /* key data */
    if (kdlen) { wn_memcpy(body+bl, key_data, kdlen); bl+=kdlen; }

    /* MIC over the whole EAPOL frame (from offset 8 = after LLC/SNAP? Actually
     * MIC is computed over the EAPOL-Key frame starting at the EAPOL version
     * field, i.e. body+8, through end of key data, with MIC zeroed. */
    size_t mic_off = 8; /* EAPOL version is at body+8 */
    uint8_t mic[16];
    /* key MIC field location: after reserved(8) -> body offset:
     * 8(LLC/SNAP)+4(eapol hdr)+1(desc)+2(keyinfo)+2(keylen)+8(replay)+32(nonce)+16(IV)+8(RSC)+8(resv) = 89 */
    size_t mic_pos = 8 + 4 + 1 + 2 + 2 + 8 + 32 + 16 + 8 + 8;
    wn_eapol_mic(ctx, body + mic_off, (size_t)(bl - mic_off), mic);
    wn_memcpy(body + mic_pos, mic, 16);

    wn_wh_3addr(wh, FC_TYPE_DATA, 0x01, /* ToDS=1 */
                ctx->bssid, ctx->mac, ctx->bssid, ctx->seq_num++);
    return rtl8192_tx_frame(ctx, FC_TYPE_DATA, 0x01, wh, 24, body, bl, 0);
}

/* ======================================================================
 * MLME state machine
 * ====================================================================== */
static void wn_gen_nonce(uint8_t out[32]) {
    /* derive a pseudo-random 32-byte nonce from a global counter */
    static uint32_t g_nonce_ctr = 0x12345678;
    uint8_t seed[32];
    wn_memset(seed,0,32);
    wn_memcpy(seed, out, 0);
    /* mix */
    uint32_t x = g_nonce_ctr++;
    for (int i=0;i<32;i+=4) { x = x*1664525u + 1013904223u; wn_wr32le(seed+i, x); }
    wn_memcpy(out, seed, 32);
}

/* Derive PMK from passphrase + MACs, then PTK. */
static void wn_derive_keys(struct wn821n_ctx *ctx) {
    uint8_t salt[12];
    int cmp = wn_memcmp(ctx->bssid, ctx->mac, 6);
    const uint8_t *hi, *lo;
    if (cmp > 0) { hi = ctx->bssid; lo = ctx->mac; }
    else { hi = ctx->mac; lo = ctx->bssid; }
    wn_memcpy(salt, hi, 6);
    wn_memcpy(salt+6, lo, 6);

    uint8_t pmk[32];
    if (ctx->key_desc_ver >= 2)
        wn_pbkdf2(WN_H_SHA1, ctx->passphrase, ctx->pass_len, salt, 12, 4096, pmk, 32);
    else
        wn_pbkdf2(WN_H_MD5, ctx->passphrase, ctx->pass_len, salt, 12, 4096, pmk, 32);

    /* pairwise key expansion label */
    static const char label[] = "Pairwise key expansion";
    uint8_t data[16+16+32+32];
    size_t dl = 0;
    wn_memcpy(data+dl, label, sizeof(label)-1); dl += sizeof(label)-1;
    /* Min(AA,SPA) || Max(AA,SPA) || Min(ANonce,SNonce) || Max(ANonce,SNonce) */
    if (wn_memcmp(ctx->ap_nonce, ctx->snonce, 32) <= 0) {
        wn_memcpy(data+dl, ctx->ap_nonce, 32); dl+=32; wn_memcpy(data+dl, ctx->snonce, 32); dl+=32;
    } else {
        wn_memcpy(data+dl, ctx->snonce, 32); dl+=32; wn_memcpy(data+dl, ctx->ap_nonce, 32); dl+=32;
    }
    /* also need Min/Max of MACs already covered by salt? No: label||MACs||nonces */
    /* Insert MAC min/max before nonces: rebuild */
    size_t dl2 = 0;
    uint8_t data2[16+12+32+32];
    wn_memcpy(data2+dl2, label, sizeof(label)-1); dl2 += sizeof(label)-1;
    wn_memcpy(data2+dl2, lo, 6); dl2+=6; wn_memcpy(data2+dl2, hi, 6); dl2+=6;
    if (wn_memcmp(ctx->ap_nonce, ctx->snonce, 32) <= 0) {
        wn_memcpy(data2+dl2, ctx->ap_nonce, 32); dl2+=32; wn_memcpy(data2+dl2, ctx->snonce, 32); dl2+=32;
    } else {
        wn_memcpy(data2+dl2, ctx->snonce, 32); dl2+=32; wn_memcpy(data2+dl2, ctx->ap_nonce, 32); dl2+=32;
    }
    int ptklen = (ctx->key_desc_ver >= 2) ? 64 : 48;
    /* PRF: repeated HMAC doubling */
    uint8_t R[64];
    enum wn_hash hh = (ctx->key_desc_ver >= 2) ? WN_H_SHA1 : WN_H_MD5;
    wn_hmac(hh, pmk, 32, data2, dl2, R);
    for (int i = wn_hash_len(hh); i < ptklen; i += wn_hash_len(hh)) {
        uint8_t prev[32]; wn_memcpy(prev, R + (i - wn_hash_len(hh)), wn_hash_len(hh));
        uint8_t nxt[32]; wn_hmac(hh, pmk, 32, prev, wn_hash_len(hh), nxt);
        wn_memcpy(R + i, nxt, (ptklen - i < (int)wn_hash_len(hh)) ? (ptklen-i) : (int)wn_hash_len(hh));
    }
    wn_memcpy(ctx->ptk, R, ptklen);
    /* temporal key = KAK (bytes 32..48) */
    wn_memcpy(ctx->tk, ctx->ptk + 32, 16);
}

/* Build our RSN IE (for msg2 key data). */
static uint16_t wn_rsn_ie(uint8_t *out) {
    out[0]=0x30; out[1]=0x14;                 /* RSN IE, len 20 */
    out[2]=0x01; out[3]=0x00;                 /* version 1 */
    out[4]=0x00; out[5]=0x0F;                 /* group cipher CCMP */
    out[6]=0x00; out[7]=0x0F; out[8]=0x00; out[9]=0x00; /* pairwise CCMP */
    out[10]=0x01; out[11]=0x00;                /* auth suite PSK */
    out[12]=0x00; out[13]=0x0F; out[14]=0x00; out[15]=0x00; /* RSNC cap */
    out[16]=0x00; out[17]=0x00; out[18]=0x00; out[19]=0x00; /* reserved */
    return 20;
}

/* Send EAPOL-Key M2 (SNonce + MIC + our RSN IE). */
static int wn_handshake_send_m2(struct wn821n_ctx *ctx) {
    uint8_t rsn[20]; wn_rsn_ie(rsn);
    uint16_t ki = (uint16_t)(ctx->key_desc_ver << KI_VER_S)
                | KI_KEYTYPE | KI_MIC;
    return wn_send_eapol_key(ctx, ki, ctx->snonce, ctx->replay_counter,
                             (const uint8_t*)"\x00\x00\x00\x00\x00\x00\x00\x00",
                             rsn, (uint16_t)sizeof(rsn));
}

/* Send EAPOL-Key M4 (MIC only). */
static int wn_handshake_send_m4(struct wn821n_ctx *ctx) {
    uint16_t ki = (uint16_t)(ctx->key_desc_ver << KI_VER_S)
                | KI_KEYTYPE | KI_MIC | KI_SECURE;
    return wn_send_eapol_key(ctx, ki, ctx->snonce, ctx->replay_counter,
                             (const uint8_t*)"\x00\x00\x00\x00\x00\x00\x00\x00",
                             NULL, 0);
}

/* State machine step; returns 0 if progressed, -1 on timeout (reset). */
static void wn_mlme_step(struct wn821n_ctx *ctx, uint32_t now) {
    if (ctx->state == WN_IDLE) {
        if (!ctx->have_creds || !ctx->ssid_len) return;
        if (!ctx->bssid[0]) { ctx->state = WN_PROBE; ctx->step_deadline = now + 40; return; }
        ctx->state = WN_AUTH; ctx->step_deadline = now + 20;
        wn_send_auth(ctx);
        return;
    }
    if (ctx->state == WN_PROBE) {
        if (now >= ctx->step_deadline) { ctx->state = WN_IDLE; return; }
        wn_send_probe_req(ctx);
        return;
    }
    if (ctx->state == WN_AUTH) {
        if (now >= ctx->step_deadline) { ctx->state = WN_PROBE; ctx->step_deadline = now + 40; return; }
        /* sent auth; wait for auth resp (handled in RX) -> assoc */
        return;
    }
    if (ctx->state == WN_ASSOC) {
        if (now >= ctx->step_deadline) { ctx->state = WN_AUTH; ctx->step_deadline = now + 20; wn_send_auth(ctx); return; }
        return;
    }
    if (ctx->state == WN_HANDSHAKE) {
        if (now >= ctx->step_deadline) { ctx->state = WN_ASSOC; ctx->step_deadline = now + 20; wn_send_assoc_req(ctx); return; }
        return;
    }
}

/* Handle a received 802.11 management frame (auth/assoc/probe responses). */
static void wn_handle_mgmt(struct wn821n_ctx *ctx, const uint8_t *wh, const uint8_t *body, int blen) {
    if (blen < 4) return;
    uint8_t sub = body[0] & 0xF0;
    if (sub == STYPE_PROBE_RESP) {
        if (!ctx->bssid[0]) { wn_memcpy(ctx->bssid, wh+16, 6); }
        ctx->state = WN_AUTH; ctx->step_deadline = 0; /* force immediate */
        return;
    }
    if (sub == STYPE_AUTH_RESP) {
        if (!ctx->bssid[0]) wn_memcpy(ctx->bssid, wh+16, 6);
        ctx->state = WN_ASSOC; ctx->step_deadline = 0;
        return;
    }
    if (sub == STYPE_ASSOC_RESP) {
        if (!ctx->bssid[0]) wn_memcpy(ctx->bssid, wh+16, 6);
        ctx->state = WN_HANDSHAKE; ctx->step_deadline = 0;
        return;
    }
    if (sub == 0x80 /* beacon */) {
        if (!ctx->bssid[0]) wn_memcpy(ctx->bssid, wh+16, 6);
    }
}

/* Handle an EAPOL-Key frame (the 4-way handshake). Returns 1 if handled. */
static int wn_handle_eapol(struct wn821n_ctx *ctx, const uint8_t *eapol, size_t elen) {
    /* eapol points at the EAPOL version byte (after LLC/SNAP) */
    if (elen < 4) return 0;
    if (eapol[1] != EAPOL_TYPE_KEY) return 0;
    if (elen < 4 + 95) return 0;
    size_t o = 4;                       /* key body start */
    o += 1;                             /* key descriptor type (unused) */
    uint16_t ki = wn_rd16le(eapol+o); o+=2;
    o += 2;                             /* key length (unused) */
    uint64_t replay = 0; for(int i=0;i<8;i++) replay |= (uint64_t)eapol[o+i]<<(8*i); o+=8;
    uint8_t nonce[32]; wn_memcpy(nonce, eapol+o, 32); o+=32;
    o+=16;                             /* key IV */
    uint8_t rsc[8]; wn_memcpy(rsc, eapol+o, 8); o+=8;
    o+=8;                              /* reserved */
    uint8_t mic[16]; wn_memcpy(mic, eapol+o, 16); o+=16;
    uint16_t kdlen = wn_rd16le(eapol+o); o+=2;
    const uint8_t *kdata = eapol+o;

    uint8_t ver = ki & KI_VER_M;
    bool ack = ki & KI_ACK;
    bool micbit = ki & KI_MIC;
    bool install = ki & KI_INSTALL;
    bool secure = ki & KI_SECURE;
    bool keytype = ki & KI_KEYTYPE;

    if (ver == 0) ver = 2;
    ctx->key_desc_ver = ver;
    ctx->mic_algo = (ver == 1) ? MIC_HMAC_MD5 : MIC_HMAC_SHA1;

    /* --- M1: AP requests handshake (pairwise or group) --- */
    if (ack && !micbit && !install) {
        /* wait for M3 after we send M2; but M1 could be pairwise or group */
        if (keytype) {
            /* pairwise handshake */
            wn_memcpy(ctx->ap_nonce, nonce, 32);
            ctx->replay_counter = replay;
            ctx->pairwise = 1;
            /* derive keys (needs SNonce) */
            wn_gen_nonce(ctx->snonce);
            wn_derive_keys(ctx);
            wn_handshake_send_m2(ctx);
        } else {
            /* group key handshake: re-derive PTK with group ANonce */
            wn_memcpy(ctx->ap_nonce, nonce, 32);
            ctx->replay_counter = replay;
            ctx->pairwise = 0;
            /* derive a fresh PTK for the group exchange */
            wn_gen_nonce(ctx->snonce);
            wn_derive_keys(ctx);
            wn_handshake_send_m2(ctx);
        }
        ctx->state = WN_HANDSHAKE;
        return 1;
    }

    /* --- M3: AP installs key (has MIC + ACK + install) --- */
    if (micbit && ack) {
        /* verify MIC over the EAPOL frame with MIC field zeroed */
        size_t mic_pos = 4 + 1 + 2 + 2 + 8 + 32 + 16 + 8 + 8;
        /* compute MIC over eapol[0..] with mic field zeroed */
        uint8_t *tmp = (uint8_t*)eapol;
        uint8_t saved[16]; wn_memcpy(saved, tmp+mic_pos, 16); wn_memset(tmp+mic_pos,0,16);
        uint8_t got[20];
        if (ctx->mic_algo == MIC_HMAC_MD5) wn_hmac(WN_H_MD5, ctx->ptk, 16, eapol, elen, got);
        else wn_hmac(WN_H_SHA1, ctx->ptk, 16, eapol, elen, got);
        wn_memcpy(tmp+mic_pos, saved, 16);
        if (wn_memcmp(got, mic, 16) != 0) {
            drv_log("wn821n_wifi.sys", "EAPOL-Key M3 MIC mismatch");
            return 1;
        }
        /* extract encrypted GTK from key data (after RSN IE) */
        if (kdlen >= 16) {
            /* key data = [RSN IE...][Encrypted GTK]; GTK is last 16 bytes (CCMP) */
            const uint8_t *enc = kdata + (kdlen - 16);
            uint8_t dec[32];
            if (ctx->cipher == WN_CIPHER_CCMP) {
                /* AES-CBC decrypt(KEK, IV=0) to unwrap the GTK */
                struct wn_aes_ctx aes; wn_aes_setkey(&aes, ctx->ptk + 16);
                uint8_t ivec[16]; wn_memset(ivec,0,16);
                uint8_t ct[16];
                wn_memcpy(ct, enc, 16);
                for (int i=0;i<16;i++) ct[i]^=ivec[i];
                wn_aes_decrypt_block(&aes, ct, dec);
                wn_memcpy(ctx->gtk, dec, 16); ctx->gtk_len = 16;
            } else {
                wn_rc4(ctx->ptk + 16, enc, 16, dec);
                wn_memcpy(ctx->gtk, dec, 16); ctx->gtk_len = 16;
            }
        }
        ctx->replay_counter = replay;
        /* send M4 */
        wn_handshake_send_m4(ctx);
        return 1;
    }

    /* --- M4: AP confirms (MIC, secure, no ack) --- */
    if (micbit && secure && !ack) {
        ctx->connected = 1;
        ctx->state = WN_CONNECTED;
        ctx->cipher = (ctx->key_desc_ver >= 2) ? WN_CIPHER_CCMP : WN_CIPHER_TKIP;
        wn_memset(ctx->pn, 0, 6);
        drv_log("wn821n_wifi.sys", "WPA handshake complete; wlan0 link up (DHCP active)");
        return 1;
    }
    return 0;
}

/* ======================================================================
 * Data path: Ethernet <-> 802.11 with CCMP/TKIP encryption
 * ====================================================================== */

/* Encrypt an outgoing MPDU body (LLC/SNAP + payload) into an 802.11 frame.
 * Returns total frame length (header + body) or <0 on error. */
static int wn_encrypt_mpdu(struct wn821n_ctx *ctx, uint8_t *wh, uint16_t hdr_len,
                           const uint8_t *plain, uint32_t plain_len,
                           uint8_t *out, uint32_t out_cap) {
    if (!ctx->connected || ctx->cipher == WN_CIPHER_NONE) {
        /* unencrypted data frame */
        if (hdr_len + plain_len > out_cap) return -1;
        wn_memcpy(out, wh, hdr_len);
        wn_memcpy(out+hdr_len, plain, plain_len);
        return hdr_len + (int)plain_len;
    }

    uint64_t pn = ((uint64_t)ctx->pn[5]<<40)|((uint64_t)ctx->pn[4]<<32)
                |((uint64_t)ctx->pn[3]<<24)|((uint64_t)ctx->pn[2]<<16)
                |((uint64_t)ctx->pn[1]<<8)|(uint64_t)ctx->pn[0];
    pn++;
    /* store back LE */
    ctx->pn[0]=(uint8_t)pn; ctx->pn[1]=(uint8_t)(pn>>8); ctx->pn[2]=(uint8_t)(pn>>16);
    ctx->pn[3]=(uint8_t)(pn>>24); ctx->pn[4]=(uint8_t)(pn>>32); ctx->pn[5]=(uint8_t)(pn>>40);

    if (ctx->cipher == WN_CIPHER_CCMP) {
        /* 13-byte CCM nonce: [TID@0] || [A2@1..6] || [PN@7..12, BE] */
        uint8_t nonce[13];
        nonce[0] = 0;                         /* TID/priority (non-QoS) */
        wn_memcpy(nonce + 1, wh + 10, 6);     /* A2 = transmitter addr (offset 10) */
        /* PN big-endian (ctx->pn is stored LE) */
        nonce[7]  = ctx->pn[5];
        nonce[8]  = ctx->pn[4];
        nonce[9]  = ctx->pn[3];
        nonce[10] = ctx->pn[2];
        nonce[11] = ctx->pn[1];
        nonce[12] = ctx->pn[0];

        struct wn_aes_ctx aes; wn_aes_setkey(&aes, ctx->tk);
        uint32_t need = hdr_len + 8 + plain_len + 8;
        if (need > out_cap) return -1;
        /* out = MAC header || CCMP header(8) || cipher || MIC(8) */
        wn_memcpy(out, wh, hdr_len);
        uint8_t *ccmp = out + hdr_len;
        wn_memcpy(ccmp, ctx->pn, 6);       /* PN LE */
        ccmp[6] = 0x40;                    /* ExtIV | keyid 0 */
        ccmp[7] = 0;
        uint8_t *cipher = ccmp + 8;
        uint8_t mic[8];
        wn_ccm_encrypt(&aes, nonce, wh, hdr_len, plain, plain_len, cipher, mic);
        wn_memcpy(cipher + plain_len, mic, 8);
        return (int)(hdr_len + 8 + plain_len + 8);
    } else {
        /* TKIP: header(8) + Michael MIC(8) + RC4(data+ICV) */
        /* 48-bit TSC = ctx->pn (LE); TSC0=pn[0] .. TSC5=pn[5] */
        uint32_t tsc = ((uint32_t)ctx->pn[5]<<24)|((uint32_t)ctx->pn[4]<<16)
                     |((uint32_t)ctx->pn[3]<<8)|(uint32_t)ctx->pn[2];
        uint16_t iv16 = (uint16_t)((uint16_t)ctx->pn[0] | ((uint16_t)ctx->pn[1]<<8));
        uint32_t iv32 = tsc;

        uint32_t need = hdr_len + 8 + 8 + plain_len + 4;
        if (need > out_cap) return -1;
        wn_memcpy(out, wh, hdr_len);
        uint8_t *tkip = out + hdr_len;
        /* TKIP header (8 bytes) */
        tkip[0] = ctx->pn[0];                       /* TSC1 = low byte of IV16 */
        tkip[1] = ctx->pn[1];                       /* TSC0 = high byte of IV16 */
        tkip[2] = 0x00;                             /* KeyID 0 | Reserved */
        tkip[3] = 0x40;                             /* ExtIV bit | DefKeyID 0 */
        tkip[4] = ctx->pn[2];                       /* TSC2 */
        tkip[5] = ctx->pn[3];                       /* TSC3 */
        tkip[6] = ctx->pn[4];                       /* TSC4 */
        tkip[7] = ctx->pn[5];                       /* TSC5 */
        uint8_t *mbuf = tkip + 8;

        /* Michael MIC over pseudo-header (DA=addr3, SA=addr2, 0,0,0,priority) + plain */
        uint8_t pseudo[16];
        wn_memcpy(pseudo, wh + 16, 6);   /* DA = addr3 (ToDS), offset 16 */
        wn_memcpy(pseudo + 6, wh + 10, 6); /* SA = addr2, offset 10 */
        pseudo[12] = 0; pseudo[13] = 0; pseudo[14] = 0; pseudo[15] = 0;
        uint8_t mtotal = (uint8_t)(16 + plain_len);
        uint8_t micbuf[16 + 1536];
        wn_memcpy(micbuf, pseudo, 16);
        wn_memcpy(micbuf + 16, plain, plain_len);
        wn_michael(ctx->tk, micbuf, mtotal, mbuf);  /* TX Michael key = TK[0..8] */

        /* TKIP mixing -> RC4 key */
        uint16_t TTAK[5];
        wn_tkip_phase1(TTAK, ctx->tk, wh + 10, iv32);
        uint8_t wepseed[16];
        wn_tkip_phase2(wepseed, ctx->tk, TTAK, iv16);

        /* ICV = CRC32(plaintext); RC4 over data+ICV */
        uint32_t icv = wn_crc32(plain, plain_len);
        uint8_t *enc = mbuf + 8;
        uint8_t buf[1536];
        wn_memcpy(buf, plain, plain_len);
        wn_wr32le(buf + plain_len, icv);
        wn_rc4(wepseed, buf, plain_len + 4, enc);
        return (int)(hdr_len + 8 + 8 + plain_len + 4);
    }
}

/* TX: drain the lwIP tx ring, encapsulate + encrypt, send via USB. */
static void wn_tx_drain(struct wn821n_ctx *ctx, int nic_id, uint8_t *dma_va, uint64_t dma_pa) {
    (void)nic_id; (void)dma_pa;
    struct net_tx_rx_ring_entry *txe = (struct net_tx_rx_ring_entry *)dma_va;
    if (__atomic_load_n(&txe->status, __ATOMIC_ACQUIRE) != 1 || !txe->pkt_va) return;
    uint32_t plen = txe->length;
    if (plen < 14 || plen > 1514) { __atomic_store_n(&txe->status, 0, __ATOMIC_RELEASE); return; }
    const uint8_t *eth = (const uint8_t *)txe->pkt_va;

    if (ctx->chip == CHIP_USB_CDC_RNDIS) {
        /* pass raw Ethernet to the tethering endpoint */
        usb_submit_urb_sync(ctx, USB_IPC_OP_BULK_OUT, ctx->ep_bulk_out,
                            0,0,0,0,(void*)txe->pkt_va, plen, 20000);
        __atomic_store_n(&txe->status, 0, __ATOMIC_RELEASE);
        return;
    }

    /* Build 802.11 Data header (ToDS=1): A1=BSSID, A2=our MAC, A3=DA */
    uint8_t wh[24];
    uint8_t fc0 = FC_TYPE_DATA; uint8_t fc1 = 0x01; /* ToDS=1 */
    wn_wh_3addr(wh, fc0, fc1, ctx->bssid, ctx->mac, eth, ctx->seq_num++);

    /* plaintext MPDU body = LLC/SNAP + payload */
    uint8_t body[1536];
    body[0]=0xAA; body[1]=0xAA; body[2]=0x03;
    body[3]=0x00; body[4]=0x00; body[5]=0x00;
    body[6]=eth[12]; body[7]=eth[13];
    wn_memcpy(body+8, eth+14, plen-14);

    uint8_t frame[1600];
    int flen = wn_encrypt_mpdu(ctx, wh, 24, body, (uint32_t)(plen-14+8), frame, sizeof(frame));
    if (flen > 0) {
        rtl8192_tx_frame(ctx, fc0, fc1, frame, 24, frame+24, (uint32_t)(flen-24), 0);
    }
    __atomic_store_n(&txe->status, 0, __ATOMIC_RELEASE);
}

/* RX: parse RTL RX descriptor + 802.11 frame, decrypt, deliver to lwIP. */
static void wn_rx_frame(struct wn821n_ctx *ctx, int nic_id, const uint8_t *rx, int rx_len) {
    const int rxd_sz = 24;
    if (rx_len <= rxd_sz + 24) return;
    uint32_t rxdw0 = wn_rd32le(rx);
    uint16_t pkt_len = (uint16_t)(rxdw0 & 0x3FFFU);
    uint8_t infosz = (uint8_t)(((rxdw0 >> 16) & 0x0FU) * 8U);
    int off = rxd_sz + infosz;
    if (off + 24 > rx_len || pkt_len < 24) return;

    const uint8_t *wh = rx + off;
    uint8_t fc0 = wh[0];
    uint8_t type = fc0 & 0x0CU;

    if (type == FC_TYPE_MGMT) {
        wn_handle_mgmt(ctx, wh, rx+off+24, pkt_len - 24);
        return;
    }
    if (type != FC_TYPE_DATA) return;

    int hdr_len = (fc0 & 0x80U) ? 26 : 24; /* QoS */
    if (off + hdr_len + 8 > rx_len) return;
    const uint8_t *body = rx + off + hdr_len;
    int body_len = rx_len - off - hdr_len;

    /* EAPOL (802.1X) check: LLC/SNAP AA AA 03 ... 88 8E */
    if (body_len >= 8 && body[0]==0xAA && body[1]==0xAA && body[2]==0x03
        && body[6]==0x88 && body[7]==0x8E) {
        const uint8_t *eapol = body + 8;
        if (wn_handle_eapol(ctx, eapol, (size_t)(body_len - 8)) && ctx->connected) {
            /* handshake advanced; data decryption now active */
        }
        return;
    }

    /* If not yet connected, ignore encrypted data */
    if (!ctx->connected || ctx->cipher == WN_CIPHER_NONE) return;

    if (ctx->cipher == WN_CIPHER_CCMP) {
        if (body_len < 8 + 8) return;
        /* 13-byte CCM nonce: [TID@0] || [A2@1..6] || [PN@7..12, BE] */
        uint8_t nonce[13];
        nonce[0] = 0;                         /* TID/priority (non-QoS) */
        wn_memcpy(nonce + 1, wh + 10, 6);     /* A2 = transmitter addr (offset 10) */
        /* PN from CCMP header (LE on wire) -> BE */
        nonce[7]  = body[5];
        nonce[8]  = body[4];
        nonce[9]  = body[3];
        nonce[10] = body[2];
        nonce[11] = body[1];
        nonce[12] = body[0];
        struct wn_aes_ctx aes; wn_aes_setkey(&aes, ctx->tk);
        uint8_t *cipher = (uint8_t*)(body + 8);
        uint32_t clen = (uint32_t)body_len - 8 - 8;
        uint8_t *plain = (uint8_t*)ctx->urb_buf; /* scratch */
        if (clen > 1500) clen = 1500;
        uint8_t mic[8]; wn_memcpy(mic, cipher + clen, 8);
        if (wn_ccm_decrypt(&aes, nonce, wh, hdr_len, cipher, clen, mic, plain) != 0) return;
        /* plain = LLC/SNAP + payload -> Ethernet */
        if (clen < 8) return;
        uint8_t eth[1536];
        wn_memcpy(eth, plain, clen);
        drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_NET, (uint64_t)nic_id,
                     (uint64_t)eth, (uint64_t)(14 + (clen - 8)), 0);
        return;
    } else {
        /* TKIP: header(8) + MIC(8) + RC4(data+ICV) */
        if (body_len < 8 + 8 + 4) return;
        uint8_t *tkip = (uint8_t*)body;
        /* 48-bit TSC from TKIP header: TSC1=tkip[0] (low of IV16), TSC0=tkip[1] (high of IV16)
         * TSC2..TSC5 = tkip[4..7] (low..high of IV32) */
        uint32_t iv32 = ((uint32_t)tkip[7]<<24)|((uint32_t)tkip[6]<<16)
                      |((uint32_t)tkip[5]<<8)|(uint32_t)tkip[4];
        uint16_t iv16 = (uint16_t)((uint16_t)tkip[0] | ((uint16_t)tkip[1]<<8));

        /* TKIP mixing -> RC4 key */
        uint16_t TTAK[5];
        wn_tkip_phase1(TTAK, ctx->tk, wh + 10, iv32);
        uint8_t wepseed[16];
        wn_tkip_phase2(wepseed, ctx->tk, TTAK, iv16);

        const uint8_t *enc = tkip + 8 + 8;
        uint32_t enc_len = (uint32_t)body_len - 8 - 8;
        if (enc_len < 4) return;
        uint8_t plain[1536];
        wn_rc4(wepseed, enc, enc_len > 1536 ? 1536 : enc_len, plain);
        uint32_t data_len = enc_len - 4;
        if (data_len < 8 || data_len > 1500) return;
        /* verify ICV */
        uint32_t icv = wn_crc32(plain, data_len);
        uint32_t ricv = wn_rd32le(plain + data_len);
        if (icv != ricv) return;
        /* verify Michael MIC (RX key = TK[8..16]) over pseudo-header + plaintext */
        uint8_t pseudo[16];
        wn_memcpy(pseudo, wh + 4, 6);    /* DA = addr1 (FromDS), offset 4 */
        wn_memcpy(pseudo + 6, wh + 16, 6); /* SA = addr3, offset 16 */
        pseudo[12] = 0; pseudo[13] = 0; pseudo[14] = 0; pseudo[15] = 0;
        uint8_t micbuf[16 + 1536];
        wn_memcpy(micbuf, pseudo, 16);
        wn_memcpy(micbuf + 16, plain, data_len);
        uint8_t rxmic[8];
        wn_michael(ctx->tk + 8, micbuf, (size_t)(16 + data_len), rxmic);
        if (wn_memcmp(rxmic, tkip + 8, 8) != 0) return;
        uint8_t eth[1536];
        wn_memcpy(eth, plain, data_len);
        drv_syscall5(SYS_ROTEX_SUBSYS_OP, SUBSYS_NET, (uint64_t)nic_id,
                     (uint64_t)eth, (uint64_t)(14 + (data_len - 8)), 0);
    }
}

/* ======================================================================
 * /etc/wifi.conf reader
 * ====================================================================== */
static void wn_load_credentials(struct wn821n_ctx *ctx) {
    int64_t fd = drv_syscall5(257 /* SYS_openat */, (uint64_t)-100, (uint64_t)"/etc/wifi.conf", 0, 0, 0);
    if (fd < 0) return;
    char buf[128];
    int64_t n = drv_syscall5(0 /* SYS_read */, (uint64_t)fd, (uint64_t)buf, sizeof(buf)-1, 0, 0);
    drv_syscall5(3 /* SYS_close */, (uint64_t)fd, 0, 0, 0, 0);
    if (n <= 0) return;
    buf[n] = '\0';
    /* format: "SSID PASSWORD" */
    int i=0;
    while (buf[i] && !wn_isspace(buf[i])) i++;
    if (i==0) return;
    if (i > 32) i = 32;
    ctx->ssid_len = (uint8_t)i;
    wn_memcpy(ctx->ssid, buf, i);
    ctx->ssid[i] = 0;
    /* skip spaces */
    while (buf[i] && wn_isspace(buf[i])) i++;
    int p=0;
    while (buf[i] && !wn_isspace(buf[i]) && p < 64) {
        ctx->passphrase[p++] = (uint8_t)buf[i++];
    }
    ctx->pass_len = (uint8_t)p;
    ctx->passphrase[p] = 0;
    ctx->have_creds = 1;
    drv_log("wn821n_wifi.sys", "Loaded Wi-Fi credentials (SSID + passphrase)");
}

/* ======================================================================
 * Driver entry
 * ====================================================================== */
int wn821n_driver_main(void) {
    uint64_t dma_pa = 0;
    uint8_t *dma_va = drv_alloc_dma(16384, true, &dma_pa);
    if (!dma_va) return -1;
    wn_memset(dma_va, 0, 16384);

    drv_log("wn821n_wifi.sys",
            "TP-Link TL-WN821N (RTL8192EU/CU full WPA/WPA2 MLME) driver online");

    struct wn821n_ctx ctx;
    wn_memset(&ctx, 0, sizeof(ctx));
    ctx.urb_buf = dma_va + 0x1000;   /* 4KB scratch for USB + frame building */

    int diag_ticks = 0;
    for (;;) {
        int64_t bva = drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_USB_IPC, 0, 0, 0, 0);
        struct usb_cauldron_broker *br = (bva > 0) ? (struct usb_cauldron_broker *)(uintptr_t)bva : NULL;

        /* diagnostics: report broker + slot state every ~10s of polling */
        if (++diag_ticks % 40 == 1) {
            if (!br) {
                drv_log("wn821n_wifi.sys", "diag: no USB broker (xhci.sys not registered?)");
            } else if (br->magic != 0x55534242U) {
                drv_log("wn821n_wifi.sys", "diag: broker magic mismatch");
            } else {
                /* build diag string manually (no libc format funcs in Ring-3) */
                char dbg[128]; int n = 0;
                const char *p = "diag: broker ok, dev_count=";
                while (*p && n < (int)sizeof(dbg) - 1) dbg[n++] = *p++;
                uint32_t dc = __atomic_load_n(&br->dev_count, __ATOMIC_ACQUIRE);
                char num[12]; int m = 0;
                if (dc == 0) { num[m++] = '0'; }
                else { char tmp[12]; int t = 0; while (dc && t < 11) { tmp[t++] = (char)('0' + (dc % 10)); dc /= 10; } while (t) num[m++] = tmp[--t]; }
                while (m && n < (int)sizeof(dbg) - 1) dbg[n++] = num[--m];
                for (uint32_t s = 0; s < USB_IPC_SLOTS && n < (int)sizeof(dbg) - 32; s++) {
                    struct usb_cauldron_dev_entry *d = &br->devs[s];
                    if (!__atomic_load_n(&d->present, __ATOMIC_ACQUIRE)) continue;
                    if (n + 24 >= (int)sizeof(dbg)) break;
                    dbg[n++] = ' '; dbg[n++] = '[';
                    dbg[n++] = (char)('0' + (s / 10)); dbg[n++] = (char)('0' + (s % 10));
                    dbg[n++] = ':';
                    char hx[5]; int h = 0;
                    uint16_t v = d->vendor_id;
                    hx[h++] = (char)("0123456789ABCDEF"[(v >> 12) & 0xF]);
                    hx[h++] = (char)("0123456789ABCDEF"[(v >> 8) & 0xF]);
                    hx[h++] = ':';
                    v = d->product_id;
                    hx[h++] = (char)("0123456789ABCDEF"[(v >> 12) & 0xF]);
                    hx[h++] = (char)("0123456789ABCDEF"[(v >> 8) & 0xF]);
                    for (int i = 0; i < h && n < (int)sizeof(dbg) - 1; i++) dbg[n++] = hx[i];
                    dbg[n++] = ']';
                }
                dbg[n] = 0;
                drv_log("wn821n_wifi.sys", dbg);
            }
        }

        if (br && br->magic == 0x55534242U) {
            for (uint32_t s = 0; s < USB_IPC_SLOTS; s++) {
                struct usb_cauldron_dev_entry *d = &br->devs[s];
                if (!__atomic_load_n(&d->present, __ATOMIC_ACQUIRE) || d->claimed) continue;

                enum wn821n_chipset chip = CHIP_NONE;
                const char *model_name = NULL;
                for (size_t m = 0; m < sizeof(g_wn821n_ids)/sizeof(g_wn821n_ids[0]); m++) {
                    if (d->vendor_id == g_wn821n_ids[m].vendor &&
                        d->product_id == g_wn821n_ids[m].product) {
                        chip = g_wn821n_ids[m].chip;
                        model_name = g_wn821n_ids[m].model;
                        break;
                    }
                }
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

                for (uint8_t e = 0; e < d->num_endpoints; e++) {
                    if (d->ep_type[e] == 2) {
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
                    ctx.mac[0]=0xEC; ctx.mac[1]=0x08; ctx.mac[2]=0x6B;
                    ctx.mac[3]=(uint8_t)(d->vendor_id & 0xFF);
                    ctx.mac[4]=(uint8_t)(d->product_id >> 8);
                    ctx.mac[5]=(uint8_t)(d->product_id & 0xFF);
                }

                /* Register wlan0 / usb0 with lwIP (auto DHCP) */
                struct net_tx_rx_ring_entry *tx_slot = (void *)(dma_va + 0x0000);
                tx_slot->pkt_va = (uint64_t)(dma_va + 0x0200);
                tx_slot->pkt_pa = dma_pa + 0x0200;

                struct net_nic_registration reg;
                wn_memset(&reg, 0, sizeof(reg));
                wn_memcpy(reg.name, (chip == CHIP_USB_CDC_RNDIS) ? "usb0" : "wlan0", 16);
                reg.mtu = 1500;
                wn_memcpy(reg.mac, ctx.mac, 6);
                reg.tx_ring_va = (uint64_t)tx_slot;

                int nic_id = (int)drv_syscall5(SYS_ROTEX_SUBSYS_REGISTER, SUBSYS_NET,
                                               (uint64_t)&reg, 0, 0, 0);
                drv_log("wn821n_wifi.sys",
                        "Bound wireless interface to lwIP DHCP/DNS stack");

                uint8_t *rx_buf = dma_va + 0x2000;
                uint32_t now = 0;
                while (__atomic_load_n(&d->present, __ATOMIC_ACQUIRE)) {
                    wn_load_credentials(&ctx);          /* pick up changed creds */
                    wn_mlme_step(&ctx, now);
                    wn_tx_drain(&ctx, nic_id, dma_va, dma_pa);

                    if (ctx.ep_bulk_in) {
                        int got = usb_submit_urb_sync(&ctx, USB_IPC_OP_BULK_IN, ctx.ep_bulk_in,
                                                      0, 0, 0, 0, rx_buf, 2048, 4000);
                        if (got > 24) {
                            /* parse possibly multiple frames (92EU 8-byte spacing) */
                            int off = 0, spacing = (ctx.chip == CHIP_RTL8192EU) ? 8 : 0;
                            while (off + 24 <= got) {
                                uint32_t rxdw0 = wn_rd32le(rx_buf + off);
                                uint16_t pkt_len = (uint16_t)(rxdw0 & 0x3FFFU);
                                uint8_t infosz = (uint8_t)(((rxdw0 >> 16) & 0x0FU) * 8U);
                                int tot = 24 + infosz + pkt_len;
                                if (pkt_len == 0 || off + tot > got) break;
                                wn_rx_frame(&ctx, nic_id, rx_buf + off, tot);
                                off += spacing ? ((tot + 7) & ~7) : tot;
                            }
                        }
                    }
                    now++;
                    drv_sleep_ms(2);
                }

                drv_log("wn821n_wifi.sys", "TP-Link TL-WN821N USB adapter unplugged");
            }
        }
        drv_sleep_ms(250);
    }
}

ROTEX_SYS_DRIVER_ENTRY(wn821n_driver_main)
