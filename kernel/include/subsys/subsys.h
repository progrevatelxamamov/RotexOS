/*
 * RotexOS - Core Subsystems Registry (Storage, Video/DRM, USB, Net, Audio, Input, TTY)
 *
 * Bridges Ring-3 `.sys` hardware drivers with the Linux ABI device nodes and
 * socket/evdev/DRM/KMS/ALSA/PipeWire interfaces expected by Arch Linux and
 * KDE Plasma 6 Wayland (`kwin_wayland`, `libinput`, `mesa`/`pixman`, `pipewire`,
 * `NetworkManager`, `systemd-udevd`).
 */

#ifndef ROTEX_SUBSYS_ALL_H
#define ROTEX_SUBSYS_ALL_H

#include <rotex/types.h>
#include <rotex/list.h>
#include <rotex/sync.h>

struct limine_framebuffer;

/* Subsystems IPC / registration opcodes for Ring-3 `.sys` drivers */
#define SUBSYS_STORAGE      1
#define SUBSYS_VIDEO        2
#define SUBSYS_USB          3
#define SUBSYS_NET          4
#define SUBSYS_AUDIO        5
#define SUBSYS_INPUT        6
#define SUBSYS_CHAR         7
#define SUBSYS_USB_IPC      8

/* Shared Ring-3 Cauldron USB Device Broker (allows modular USB `.sys` drivers
 * such as `wn821n_wifi.sys` to perform Control & Bulk transfers via `xhci.sys`!) */
#define USB_IPC_SLOTS       8
#define USB_IPC_OP_CONTROL  1
#define USB_IPC_OP_BULK_IN  2
#define USB_IPC_OP_BULK_OUT 3

struct usb_cauldron_dev_entry {
    uint8_t  present;
    uint8_t  claimed;
    uint8_t  speed;
    uint8_t  dev_class;
    uint8_t  dev_subclass;
    uint8_t  dev_protocol;
    uint16_t vendor_id;
    uint16_t product_id;
    uint16_t bcd_device;
    uint8_t  num_endpoints;
    uint8_t  ep_addr[12];  /* Raw USB bEndpointAddress (e.g. 0x81 IN, 0x02 OUT) */
    uint8_t  ep_type[12];  /* 0=CTRL, 1=ISOC, 2=BULK, 3=INTR */
    uint16_t ep_mps[12];
};

struct usb_cauldron_urb {
    volatile uint32_t status;      /* 0=idle, 1=pending, 2=done, 3=err */
    uint32_t          slot_idx;
    uint32_t          op;          /* USB_IPC_OP_* */
    uint8_t           ep_addr;
    uint8_t           bmRequestType;
    uint8_t           bRequest;
    uint8_t           reserved;
    uint16_t          wValue;
    uint16_t          wIndex;
    uint32_t          length;
    int32_t           actual_or_rc;
    uint32_t          timeout_us;
    uint64_t          data_va;     /* Shared Ring-3 Pot buffer VA */
};

struct usb_cauldron_broker {
    uint32_t                      magic; /* 0x55534242 'USBB' */
    volatile uint32_t             dev_count;
    struct usb_cauldron_dev_entry devs[USB_IPC_SLOTS];
    struct usb_cauldron_urb       urb;
};

/* ==========================================================================
 * 1. STORAGE SUBSYSTEM (Block layer, GPT/MBR Partition Parser, Ring-3 queues)
 * ========================================================================== */
#define BLK_REQ_READ        0
#define BLK_REQ_WRITE       1
#define BLK_REQ_FLUSH       2

struct blk_io_ring_entry {
    volatile uint32_t status;   /* 0=free, 1=pending, 2=done, 3=error */
    uint32_t          op;       /* BLK_REQ_READ / WRITE / FLUSH */
    uint64_t          lba;
    uint32_t          sector_count;
    uint32_t          reserved;
    uint64_t          dma_vaddr; /* Shared Ring-3 Pot buffer VA */
    uint64_t          dma_paddr; /* Physical address for AHCI/NVMe DMA */
};

typedef struct block_device {
    struct list_head  node;
    char              name[32];         /* e.g. "nvme0n1", "sda", "sda1" */
    uint32_t          id;
    uint32_t          sector_size;
    uint64_t          total_sectors;
    uint64_t          lba_offset;       /* Non-zero for GPT/MBR partitions */
    struct block_device *parent_disk;

    /* Ring-3 `.sys` shared request ring */
    struct blk_io_ring_entry *ring_virt;
    ksemaphore_t      req_sem;
    ksemaphore_t      done_sem;
    spinlock_t        io_lock;

    /* Optional direct kernel fallback callback (e.g. RAM disk) */
    int (*direct_rw)(struct block_device *bdev, bool write, uint64_t lba,
                     uint32_t count, void *buf);
    void *priv;
} block_device_t;

void storage_subsys_init(void);
block_device_t *storage_register_ring3_disk(const char *name, uint32_t sector_size,
                                            uint64_t total_sectors,
                                            struct blk_io_ring_entry *shared_ring);
int  storage_rw_sectors(block_device_t *bdev, bool write, uint64_t lba,
                        uint32_t count, void *buf);
int  storage_probe_partitions(block_device_t *disk);
void storage_automount_arch_root(void);

/* ==========================================================================
 * 2. VIDEO / DRM-KMS / FBDEV SUBSYSTEM (Wayland / KWin6 / Dumb Buffers)
 * ========================================================================== */
struct video_display_info {
    uint64_t fb_phys;
    void    *fb_virt;
    virt_addr_t fb_ring3_pot_va;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint16_t bpp;
    uint32_t fourcc; /* DRM_FORMAT_XRGB8888 = 0x34325258 */
    char     driver_name[32];
};

void video_subsys_init(struct limine_framebuffer *boot_fb);
int  video_register_ring3_gpu(const struct video_display_info *info);
const struct video_display_info *video_get_primary_display(void);

/* ==========================================================================
 * 3. INPUT / EVDEV SUBSYSTEM (Linux `/dev/input/event*` for libinput/Wayland)
 * ========================================================================== */
/* Exact Linux `struct input_event` (24 bytes on x86_64) */
struct linux_input_event {
    int64_t  tv_sec;
    int64_t  tv_usec;
    uint16_t type;
    uint16_t code;
    int32_t  value;
};

#define EV_SYN              0x00
#define EV_KEY              0x01
#define EV_REL              0x02
#define EV_ABS              0x03
#define SYN_REPORT          0x00

void input_subsys_init(void);
int  input_register_evdev(const char *name, bool is_pointer, bool is_keyboard);
void input_push_event(int dev_idx, uint16_t type, uint16_t code, int32_t value);
void tty_console_push_char(char c);

/* ==========================================================================
 * 4. USB CORE SUBSYSTEM (xHCI USB 3.x + EHCI USB 2.0 + HID + Mass Storage)
 * ========================================================================== */
struct usb_device_desc_summary {
    uint8_t  bus_id;
    uint8_t  port_id;
    uint8_t  speed;     /* 1=Low, 2=Full, 3=High(EHCI), 4=Super(xHCI) */
    uint8_t  dev_class;
    uint8_t  dev_subclass;
    uint8_t  dev_protocol;
    uint16_t vendor_id;
    uint16_t product_id;
};

void usb_subsys_init(void);
int  usb_register_controller(const char *hc_type, uint16_t pci_bdf);
int  usb_announce_device(const struct usb_device_desc_summary *dev);

/* ==========================================================================
 * 5. NETWORK SUBSYSTEM (Ethernet, ARP, IPv4, ICMP, UDP, TCP, Unix, Netlink)
 * ========================================================================== */
struct net_tx_rx_ring_entry {
    volatile uint32_t status; /* 0=empty, 1=ready */
    uint32_t          length;
    uint64_t          pkt_va; /* Shared Ring-3 Pot packet buffer */
    uint64_t          pkt_pa;
};

struct net_nic_registration {
    char     name[16];      /* e.g. "eth0" */
    uint8_t  mac[6];
    uint16_t mtu;
    virt_addr_t tx_ring_va;
    virt_addr_t rx_ring_va;
};

void net_subsys_init(void);
int  net_register_ring3_nic(const struct net_nic_registration *reg);
void net_rx_packet(int nic_id, const void *frame, size_t len);

/* ==========================================================================
 * 6. AUDIO SUBSYSTEM (ALSA `/dev/snd/pcmC0D0p`, `/dev/snd/controlC0`, `/dev/dsp`)
 * ========================================================================== */
struct audio_pcm_ring {
    volatile uint64_t write_pos;
    volatile uint64_t read_pos;
    uint32_t          sample_rate; /* 48000 Hz */
    uint16_t          channels;    /* 2 (Stereo) */
    uint16_t          bits;        /* 16-bit S16_LE */
    uint32_t          buffer_bytes;
    virt_addr_t       pcm_va;
    phys_addr_t       pcm_pa;
};

void audio_subsys_init(void);
int  audio_register_ring3_pcm(const char *driver_name, struct audio_pcm_ring *ring);

/* Initialize all kernel subsystems */
void subsystems_init_all(struct limine_framebuffer *boot_fb);
int  usb_format_proc_devices(char *buf, size_t max_len);
int  net_format_proc_dev(char *buf, size_t max_len);
int  storage_format_proc_partitions(char *buf, size_t max_len);
int  storage_mount_block_by_name(const char *dev_path, const char *target_dir);

/* lwIP Kernel Socket Helpers for AF_INET (TCP, UDP, DNS, ICMP) */
int     net_lwip_dns_resolve(const char *hostname, uint32_t *out_ipv4_be);
void   *net_lwip_tcp_new_conn(void);
int     net_lwip_tcp_connect(void *handle, uint32_t ipv4_be, uint16_t port_host);
int     net_lwip_tcp_bind_listen(void *handle, uint16_t port_host);
void   *net_lwip_tcp_accept(void *handle, bool nonblock);
ssize_t net_lwip_tcp_send(void *handle, const void *buf, size_t len);
ssize_t net_lwip_tcp_recv(void *handle, void *buf, size_t len, bool nonblock);
short   net_lwip_tcp_poll(void *handle, short events);
void    net_lwip_tcp_close(void *handle);

void   *net_lwip_udp_new_sock(void);
int     net_lwip_udp_bind(void *handle, uint16_t port_host);
ssize_t net_lwip_udp_sendto(void *handle, const void *buf, size_t len, uint32_t ipv4_be, uint16_t port_host);
ssize_t net_lwip_udp_recvfrom(void *handle, void *buf, size_t len, uint32_t *src_ip_be, uint16_t *src_port_host, bool nonblock);
short   net_lwip_udp_poll(void *handle, short events);
void    net_lwip_udp_close(void *handle);

int     net_lwip_icmp_ping(uint32_t ipv4_be, uint16_t seq, uint32_t timeout_ms, uint32_t *out_rtt_us);
uint32_t net_get_primary_ipv4_be(void);

#endif /* ROTEX_SUBSYS_ALL_H */
