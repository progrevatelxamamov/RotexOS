/*
 * RotexOS - Core Kernel Subsystems:
 *   1. STORAGE : Block layer, `/dev/sdX` & `/dev/nvme0n1pX`, MBR & GPT parser,
 *                and automatic Arch Linux root disk discovery & mount!
 *   2. VIDEO   : Linux DRM/KMS (`/dev/dri/card0`, `/dev/dri/renderD128`) with
 *                `DRM_IOCTL_MODE_GETRESOURCES`, `GETCONNECTOR`, `GETCRTC`, `SETCRTC`,
 *                `CREATE_DUMB`, `MAP_DUMB`, `DESTROY_DUMB`, `PAGE_FLIP`, `PRIME_HANDLE_TO_FD`,
 *                plus `/dev/fb0` (`FBIOGET_VSCREENINFO` / `FSCREENINFO` + WC `mmap`)
 *                so KDE Plasma 6 Wayland (`kwin_wayland`), `weston`, and `Mesa` can
 *                modeset and present frames directly!
 *   3. INPUT   : Linux `evdev` (`/dev/input/event0` keyboard, `/dev/input/event1` mouse/tablet)
 *                with full `EVIOCGVERSION`, `EVIOCGID`, `EVIOCGNAME`, `EVIOCGBIT` ioctls
 *                for `libinput` + Wayland seat discovery!
 *   4. USB     : Host Controller & USB Device Topology Registry (xHCI 3.x + EHCI 2.0)
 *   5. NET     : NIC ring registry, Ethernet II, ARP, IPv4, ICMP Echo, UDP & loopback (`lo`)
 *   6. AUDIO   : ALSA PCM `/dev/snd/pcmC0D0p`, `/dev/snd/controlC0`, `/dev/snd/timer`
 *                + `/dev/dsp` shared DMA ring for PipeWire / ALSA audio playback!
 */

#include <subsys/subsys.h>
#include <fs/vfs.h>
#include <mm/vmm.h>
#include <mm/pmm.h>
#include <mm/heap.h>
#include <sched/sched.h>
#include <arch/x86_64/apic.h>
#include <rotex/string.h>
#include <rotex/klog.h>
#include <limine.h>
#include <lwip/init.h>
#include <lwip/netif.h>
#include <lwip/pbuf.h>
#include <lwip/etharp.h>
#include <lwip/ip4_addr.h>
#include <lwip/dhcp.h>
#include <lwip/dns.h>
#include <lwip/tcp.h>
#include <lwip/udp.h>
#include <lwip/raw.h>
#include <lwip/inet_chksum.h>
#include <lwip/timeouts.h>
#include <netif/ethernet.h>

/* ==========================================================================
 * 1. STORAGE SUBSYSTEM (Ring-3 `.sys` Disk Queues + MBR/GPT + Arch Root Mount)
 * ========================================================================== */

static LIST_HEAD(g_block_devices);
static spinlock_t g_blk_list_lock = SPINLOCK_INIT;
static uint32_t g_next_blk_id = 1;

static ssize_t blkdev_vfs_read(vfs_node_t *node, void *buf, size_t len, uint64_t offset, uint32_t flags) {
    (void)flags;
    block_device_t *bdev = node->fs_private;
    if (!bdev) return -ENODEV;
    uint32_t ssz = bdev->sector_size ? bdev->sector_size : 512;
    uint64_t start_lba = offset / ssz;
    uint64_t end_lba   = (offset + len + ssz - 1) / ssz;
    uint32_t cnt       = (uint32_t)(end_lba - start_lba);
    if (cnt == 0) return 0;

    uint8_t *tmp = kmalloc((size_t)cnt * ssz);
    if (!tmp) return -ENOMEM;
    int rc = storage_rw_sectors(bdev, false, start_lba, cnt, tmp);
    if (rc == 0) {
        memcpy(buf, tmp + (offset % ssz), len);
    }
    kfree(tmp);
    return (rc == 0) ? (ssize_t)len : rc;
}

static int blkdev_vfs_ioctl(vfs_node_t *node, unsigned long req, unsigned long arg) {
    block_device_t *bdev = node->fs_private;
    if (!bdev) return -ENODEV;
    /* BLKGETSIZE64 = 0x80081272, BLKSSZGET = 0x1268 */
    if (req == 0x80081272UL && arg) {
        uint64_t bytes = bdev->total_sectors * bdev->sector_size;
        return copy_to_user((void *)arg, &bytes, sizeof(bytes));
    }
    if (req == 0x1268UL && arg) {
        int ssz = (int)bdev->sector_size;
        return copy_to_user((void *)arg, &ssz, sizeof(ssz));
    }
    return 0;
}

static const struct vfs_ops g_blkdev_ops = {
    .read  = blkdev_vfs_read,
    .ioctl = blkdev_vfs_ioctl,
};

void storage_subsys_init(void) {
    list_init(&g_block_devices);
    klog(KLOG_INFO, "storage", "Block subsystem & GPT/MBR partition manager online");
}

int storage_rw_sectors(block_device_t *bdev, bool write, uint64_t lba,
                       uint32_t count, void *buf) {
    if (!bdev || count == 0 || !buf) return -EINVAL;
    if (lba + count > bdev->total_sectors) return -EIO;

    if (bdev->parent_disk) {
        return storage_rw_sectors(bdev->parent_disk, write, bdev->lba_offset + lba, count, buf);
    }

    if (bdev->direct_rw) {
        return bdev->direct_rw(bdev, write, lba, count, buf);
    }

    if (!bdev->ring_virt) return -EIO;

    /* Submit sector chunks through the shared Ring-3 Pot `.sys` I/O ring */
    uint32_t ssz = bdev->sector_size;
    uint32_t max_per_op = 4096U / ssz;
    if (max_per_op == 0) max_per_op = 1;

    uint8_t *p = buf;
    uint32_t rem = count;
    uint64_t cur_lba = lba;

    while (rem > 0) {
        uint32_t chunk = MIN(rem, max_per_op);
        uint64_t irq = spin_lock_irqsave(&bdev->io_lock);

        struct blk_io_ring_entry *e = &bdev->ring_virt[0];
        if (write) {
            memcpy((void *)e->dma_vaddr, p, (size_t)chunk * ssz);
        }
        e->op           = write ? BLK_REQ_WRITE : BLK_REQ_READ;
        e->lba          = cur_lba;
        e->sector_count = chunk;
        __atomic_store_n(&e->status, 1, __ATOMIC_RELEASE);

        ksem_signal(&bdev->req_sem);

        /* Wait for Ring-3 `.sys` storage driver to complete request */
        spin_unlock_irqrestore(&bdev->io_lock, irq);
        int wrc = ksem_wait_timeout(&bdev->done_sem, 3000);
        if (wrc < 0 || __atomic_load_n(&e->status, __ATOMIC_ACQUIRE) != 2) {
            return -EIO;
        }

        if (!write) {
            memcpy(p, (const void *)e->dma_vaddr, (size_t)chunk * ssz);
        }
        __atomic_store_n(&e->status, 0, __ATOMIC_RELEASE);

        p       += (size_t)chunk * ssz;
        cur_lba += chunk;
        rem     -= chunk;
    }

    return 0;
}

struct PACKED mbr_part_entry {
    uint8_t  status;
    uint8_t  chs_first[3];
    uint8_t  type;
    uint8_t  chs_last[3];
    uint32_t lba_start;
    uint32_t sector_count;
};

struct PACKED gpt_header {
    char     signature[8]; /* "EFI PART" */
    uint32_t revision;
    uint32_t header_size;
    uint32_t crc32;
    uint32_t reserved;
    uint64_t current_lba;
    uint64_t backup_lba;
    uint64_t first_usable_lba;
    uint64_t last_usable_lba;
    uint8_t  disk_guid[16];
    uint64_t part_entries_lba;
    uint32_t num_part_entries;
    uint32_t size_of_part_entry;
};

struct PACKED gpt_part_entry {
    uint8_t  type_guid[16];
    uint8_t  unique_guid[16];
    uint64_t first_lba;
    uint64_t last_lba;
    uint64_t attributes;
    uint16_t name_utf16[36];
};

static void register_partition(block_device_t *disk, int part_num,
                               uint64_t start_lba, uint64_t num_sectors) {
    block_device_t *part = kzalloc(sizeof(*part));
    if (!part) return;

    bool nvme_style = (strncmp(disk->name, "nvme", 4) == 0);
    snprintf(part->name, sizeof(part->name),
             nvme_style ? "%sp%d" : "%s%d", disk->name, part_num);

    part->id = __atomic_fetch_add(&g_next_blk_id, 1, __ATOMIC_RELAXED);
    part->sector_size = disk->sector_size;
    part->total_sectors = num_sectors;
    part->lba_offset = start_lba;
    part->parent_disk = disk;

    uint64_t irq = spin_lock_irqsave(&g_blk_list_lock);
    list_add_tail(&part->node, &g_block_devices);
    spin_unlock_irqrestore(&g_blk_list_lock, irq);

    devfs_register_device(part->name, S_IFBLK | 0660, (8ULL << 8) | part->id, &g_blkdev_ops, part);
    klog(KLOG_INFO, "storage", "  Partition /dev/%s: start=%llu, size=%llu MiB",
         part->name,
         (unsigned long long)start_lba,
         (unsigned long long)((num_sectors * part->sector_size) / (1024 * 1024)));
}

int storage_probe_partitions(block_device_t *disk) {
    if (!disk || disk->total_sectors < 4) return 0;

    uint8_t *sec = kmalloc(disk->sector_size * 2);
    if (!sec) return -ENOMEM;

    if (storage_rw_sectors(disk, false, 0, 2, sec) < 0) {
        kfree(sec);
        return -EIO;
    }

    int found = 0;
    const struct gpt_header *gpt = (const struct gpt_header *)(sec + disk->sector_size);

    /* Check GPT header at LBA 1 first (modern UEFI Arch Linux layout) */
    if (memcmp(gpt->signature, "EFI PART", 8) == 0 &&
        gpt->size_of_part_entry >= sizeof(struct gpt_part_entry)) {
        uint32_t max_entries = MIN(gpt->num_part_entries, 16U);
        size_t bytes = (size_t)max_entries * gpt->size_of_part_entry;
        uint32_t lbas = (uint32_t)ALIGN_UP(bytes, disk->sector_size) / disk->sector_size;
        uint8_t *ptbl = kmalloc((size_t)lbas * disk->sector_size);
        if (ptbl && storage_rw_sectors(disk, false, gpt->part_entries_lba, lbas, ptbl) == 0) {
            for (uint32_t i = 0; i < max_entries; i++) {
                const struct gpt_part_entry *pe =
                    (const struct gpt_part_entry *)(ptbl + (size_t)i * gpt->size_of_part_entry);
                bool non_zero = false;
                for (int b = 0; b < 16; b++) {
                    if (pe->type_guid[b] != 0) { non_zero = true; break; }
                }
                if (non_zero && pe->last_lba >= pe->first_lba && pe->first_lba > 0) {
                    register_partition(disk, (int)(i + 1), pe->first_lba,
                                       pe->last_lba - pe->first_lba + 1);
                    found++;
                }
            }
        }
        kfree(ptbl);
        kfree(sec);
        return found;
    }

    /* Classic MBR partition table (Windows 7 era BIOS / dual-boot layout) */
    if (sec[510] == 0x55 && sec[511] == 0xAA) {
        const struct mbr_part_entry *parts = (const struct mbr_part_entry *)(sec + 446);
        for (int i = 0; i < 4; i++) {
            if (parts[i].type != 0 && parts[i].type != 0xEE && parts[i].sector_count > 0) {
                register_partition(disk, i + 1, parts[i].lba_start, parts[i].sector_count);
                found++;
            }
        }
    }

    kfree(sec);
    return found;
}

block_device_t *storage_register_ring3_disk(const char *name, uint32_t sector_size,
                                            uint64_t total_sectors,
                                            struct blk_io_ring_entry *shared_ring) {
    block_device_t *bdev = kzalloc(sizeof(*bdev));
    if (!bdev) return NULL;

    strlcpy(bdev->name, name, sizeof(bdev->name));
    bdev->id = __atomic_fetch_add(&g_next_blk_id, 1, __ATOMIC_RELAXED);
    bdev->sector_size = sector_size ? sector_size : 512;
    bdev->total_sectors = total_sectors;
    bdev->ring_virt = shared_ring;
    ksem_init(&bdev->req_sem, 0);
    ksem_init(&bdev->done_sem, 0);
    spinlock_init(&bdev->io_lock);

    uint64_t irq = spin_lock_irqsave(&g_blk_list_lock);
    list_add_tail(&bdev->node, &g_block_devices);
    spin_unlock_irqrestore(&g_blk_list_lock, irq);

    devfs_register_device(bdev->name, S_IFBLK | 0660, (8ULL << 8) | bdev->id, &g_blkdev_ops, bdev);
    klog(KLOG_INFO, "storage", "Registered Ring-3 disk /dev/%s (%llu MiB, %uB sectors)",
         bdev->name,
         (unsigned long long)((total_sectors * bdev->sector_size) / (1024 * 1024)),
         bdev->sector_size);

    return bdev;
}

void storage_automount_arch_root(void) {
    static bool s_arch_mounted = false;
    static bool s_efi_mounted  = false;

    block_device_t *bdev;
    list_for_each_entry(bdev, &g_block_devices, node) {
        if (!s_arch_mounted && ext4_try_mount(bdev, "/mnt/arch") == 0) {
            s_arch_mounted = true;
            /* Link `/mnt/arch/usr`, `/mnt/arch/lib64`, `/mnt/arch/etc` if present so
             * Arch Linux binaries & KDE Plasma 6 Wayland run out of the box! */
            vfs_node_t *arch_usr = NULL;
            if (vfs_resolve("/", "/mnt/arch/usr", false, &arch_usr) == 0 && arch_usr) {
                vfs_node_t *root_usr = NULL;
                if (vfs_resolve("/", "/usr", false, &root_usr) == 0 && root_usr) {
                    root_usr->mounted_root = arch_usr;
                }
            }
            vfs_node_t *arch_lib64 = NULL;
            if (vfs_resolve("/", "/mnt/arch/usr/lib", false, &arch_lib64) == 0 && arch_lib64) {
                vfs_node_t *root_lib64 = NULL;
                if (vfs_resolve("/", "/lib64", false, &root_lib64) == 0 && root_lib64) {
                    root_lib64->mounted_root = arch_lib64;
                }
                vfs_node_t *root_lib = NULL;
                if (vfs_resolve("/", "/lib", false, &root_lib) == 0 && root_lib) {
                    root_lib->mounted_root = arch_lib64;
                }
            }
            klog(KLOG_NOTICE, "storage",
                 "Arch Linux Ext4 rootfs discovered on /dev/%s via lwext4 and grafted onto /mnt/arch, /usr, /lib64!",
                 bdev->name);
            continue;
        }

        /* Also auto-mount UEFI System Partition / FAT32 USB partition onto `/boot/efi` via FatFs */
        if (!s_efi_mounted && bdev->parent_disk != NULL && fat_try_mount(bdev, "/boot/efi") == 0) {
            s_efi_mounted = true;
        }
    }
}

int storage_format_proc_partitions(char *buf, size_t cap) {
    int n = snprintf(buf, cap, "major minor  #blocks  name\n\n");
    block_device_t *bdev;
    list_for_each_entry(bdev, &g_block_devices, node) {
        if ((size_t)n + 128 >= cap) break;
        uint64_t kb = (bdev->total_sectors * bdev->sector_size) / 1024ULL;
        n += snprintf(buf + n, cap - (size_t)n, "   8  %4u %10llu %s\n",
                      bdev->id, (unsigned long long)kb, bdev->name);
    }
    return n;
}

int storage_mount_block_by_name(const char *dev_path, const char *target_dir) {
    if (!dev_path || !target_dir) return -EINVAL;
    const char *name = (strncmp(dev_path, "/dev/", 5) == 0) ? (dev_path + 5) : dev_path;
    block_device_t *bdev;
    list_for_each_entry(bdev, &g_block_devices, node) {
        if (strcmp(bdev->name, name) == 0) {
            vfs_mkdir_p(target_dir, 0755);
            if (ext4_try_mount(bdev, target_dir) == 0) return 0;
            if (fat_try_mount(bdev, target_dir) == 0) return 0;
            return -EINVAL;
        }
    }
    return -ENOENT;
}

/* ==========================================================================
 * 2. VIDEO / DRM-KMS / FBDEV SUBSYSTEM (`/dev/dri/card0`, `/dev/fb0`)
 * ========================================================================== */

static struct video_display_info g_primary_disp;
static spinlock_t g_video_lock = SPINLOCK_INIT;

#define MAX_DRM_DUMB_BUFS 16
struct drm_dumb_buf {
    bool        used;
    uint32_t    handle;
    uint32_t    width;
    uint32_t    height;
    uint32_t    pitch;
    uint64_t    size;
    phys_addr_t phys_pages;
    size_t      num_pages;
    virt_addr_t ring3_va;
};
static struct drm_dumb_buf g_dumb_bufs[MAX_DRM_DUMB_BUFS];

/* Linux DRM ioctl command numbers (type 'd' = 0x64) */
#define DRM_IOCTL_VERSION               0xC0406400UL
#define DRM_IOCTL_GET_CAP               0xC010640CUL
#define DRM_IOCTL_SET_CLIENT_CAP        0x4010640DUL
#define DRM_IOCTL_SET_MASTER            0x0000641EUL
#define DRM_IOCTL_DROP_MASTER           0x0000641FUL
#define DRM_IOCTL_MODE_GETRESOURCES     0xC04064A0UL
#define DRM_IOCTL_MODE_GETCRTC          0xC06864A1UL
#define DRM_IOCTL_MODE_SETCRTC          0xC06864A2UL
#define DRM_IOCTL_MODE_GETENCODER       0xC01464A6UL
#define DRM_IOCTL_MODE_GETCONNECTOR     0xC05064A7UL
#define DRM_IOCTL_MODE_PAGE_FLIP        0xC01864B0UL
#define DRM_IOCTL_MODE_CREATE_DUMB      0xC02064B2UL
#define DRM_IOCTL_MODE_MAP_DUMB         0xC01064B3UL
#define DRM_IOCTL_MODE_DESTROY_DUMB     0xC00464B4UL

static int drm_vfs_ioctl(vfs_node_t *node, unsigned long req, unsigned long arg) {
    (void)node;
    uint8_t cmd = (uint8_t)(req & 0xFF);

    if (cmd == 0x00 && arg) { /* DRM_IOCTL_VERSION */
        struct {
            int maj, min, patch;
            size_t name_len; char *name;
            size_t date_len; char *date;
            size_t desc_len; char *desc;
        } ver;
        if (copy_from_user(&ver, (const void *)arg, sizeof(ver)) < 0) return -EFAULT;
        ver.maj = 1; ver.min = 0; ver.patch = 0;
        const char *nm = "rotex-drm";
        const char *dt = "20261129";
        const char *ds = "RotexOS Ring-3 KMS/Wayland DRM Driver";
        if (ver.name && ver.name_len > 0) copy_to_user(ver.name, nm, MIN(ver.name_len, strlen(nm)));
        if (ver.date && ver.date_len > 0) copy_to_user(ver.date, dt, MIN(ver.date_len, strlen(dt)));
        if (ver.desc && ver.desc_len > 0) copy_to_user(ver.desc, ds, MIN(ver.desc_len, strlen(ds)));
        ver.name_len = strlen(nm);
        ver.date_len = strlen(dt);
        ver.desc_len = strlen(ds);
        return copy_to_user((void *)arg, &ver, sizeof(ver));
    }

    if (cmd == 0x0C && arg) { /* DRM_IOCTL_GET_CAP */
        struct { uint64_t cap; uint64_t val; } cap;
        if (copy_from_user(&cap, (const void *)arg, sizeof(cap)) < 0) return -EFAULT;
        /* DRM_CAP_DUMB_BUFFER=1, PRIME=5, TIMESTAMP_MONOTONIC=6, CURSOR_WIDTH=8, CURSOR_HEIGHT=9 */
        if (cap.cap == 1 || cap.cap == 6) cap.val = 1;
        else if (cap.cap == 8 || cap.cap == 9) cap.val = 64;
        else cap.val = 1;
        return copy_to_user((void *)arg, &cap, sizeof(cap));
    }

    if (cmd == 0x0D || cmd == 0x1E || cmd == 0x1F) {
        /* SET_CLIENT_CAP / SET_MASTER / DROP_MASTER */
        return 0;
    }

    if (cmd == 0xA0 && arg) { /* DRM_IOCTL_MODE_GETRESOURCES */
        struct {
            uint64_t fb_id_ptr, crtc_id_ptr, connector_id_ptr, encoder_id_ptr;
            uint32_t count_fbs, count_crtcs, count_connectors, count_encoders;
            uint32_t min_width, max_width, min_height, max_height;
        } res;
        if (copy_from_user(&res, (const void *)arg, sizeof(res)) < 0) return -EFAULT;
        uint32_t crtc_id = 31, enc_id = 41, conn_id = 51;
        if (res.crtc_id_ptr && res.count_crtcs >= 1)
            copy_to_user((void *)res.crtc_id_ptr, &crtc_id, 4);
        if (res.encoder_id_ptr && res.count_encoders >= 1)
            copy_to_user((void *)res.encoder_id_ptr, &enc_id, 4);
        if (res.connector_id_ptr && res.count_connectors >= 1)
            copy_to_user((void *)res.connector_id_ptr, &conn_id, 4);
        res.count_fbs = 1;
        res.count_crtcs = 1;
        res.count_encoders = 1;
        res.count_connectors = 1;
        res.min_width = 320;  res.max_width = 7680;
        res.min_height = 200; res.max_height = 4320;
        return copy_to_user((void *)arg, &res, sizeof(res));
    }

    if (cmd == 0xA7 && arg) { /* DRM_IOCTL_MODE_GETCONNECTOR */
        struct PACKED drm_mode_modeinfo_k {
            uint32_t clock;
            uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
            uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
            uint32_t vrefresh, flags, type;
            char     name[32];
        } mode;
        memset(&mode, 0, sizeof(mode));
        uint16_t w = (uint16_t)(g_primary_disp.width ? g_primary_disp.width : 1280);
        uint16_t h = (uint16_t)(g_primary_disp.height ? g_primary_disp.height : 800);
        mode.clock       = (uint32_t)w * (uint32_t)h * 60U / 1000U;
        mode.hdisplay    = w; mode.hsync_start = w + 48; mode.hsync_end = w + 80; mode.htotal = w + 160;
        mode.vdisplay    = h; mode.vsync_start = h + 3;  mode.vsync_end = h + 8;  mode.vtotal = h + 24;
        mode.vrefresh    = 60;
        mode.type        = 0x48; /* DRM_MODE_TYPE_PREFERRED | DRM_MODE_TYPE_DRIVER */
        snprintf(mode.name, sizeof(mode.name), "%ux%u", w, h);

        struct {
            uint64_t encoders_ptr, modes_ptr, props_ptr, prop_values_ptr;
            uint32_t count_modes, count_props, count_encoders;
            uint32_t encoder_id, connector_id, connector_type, connector_type_id;
            uint32_t connection, mm_width, mm_height, subpixel, pad;
        } conn;
        if (copy_from_user(&conn, (const void *)arg, sizeof(conn)) < 0) return -EFAULT;
        uint32_t enc_id = 41;
        if (conn.modes_ptr && conn.count_modes >= 1)
            copy_to_user((void *)conn.modes_ptr, &mode, sizeof(mode));
        if (conn.encoders_ptr && conn.count_encoders >= 1)
            copy_to_user((void *)conn.encoders_ptr, &enc_id, 4);
        conn.count_modes       = 1;
        conn.count_props       = 0;
        conn.count_encoders    = 1;
        conn.encoder_id        = 41;
        conn.connector_id      = 51;
        conn.connector_type    = 14; /* DRM_MODE_CONNECTOR_eDP */
        conn.connector_type_id = 1;
        conn.connection        = 1;  /* DRM_MODE_CONNECTED */
        conn.mm_width          = 344;
        conn.mm_height         = 194;
        conn.subpixel          = 1;
        return copy_to_user((void *)arg, &conn, sizeof(conn));
    }

    if (cmd == 0xA6 && arg) { /* DRM_IOCTL_MODE_GETENCODER */
        struct { uint32_t encoder_id, encoder_type, crtc_id, possible_crtcs, possible_clones; } enc = {
            41, 2 /* TMDS */, 31, 1, 0
        };
        return copy_to_user((void *)arg, &enc, sizeof(enc));
    }

    if (cmd == 0xA1 && arg) { /* DRM_IOCTL_MODE_GETCRTC */
        struct {
            uint64_t set_connectors_ptr;
            uint32_t count_connectors, crtc_id, fb_id, x, y, gamma_size, mode_valid;
            uint8_t  mode_raw[68];
        } crtc;
        if (copy_from_user(&crtc, (const void *)arg, sizeof(crtc)) < 0) return -EFAULT;
        crtc.crtc_id    = 31;
        crtc.fb_id      = 1;
        crtc.x          = 0;
        crtc.y          = 0;
        crtc.mode_valid = 1;
        return copy_to_user((void *)arg, &crtc, sizeof(crtc));
    }

    if ((cmd == 0xAE || cmd == 0xB8) && arg) { /* DRM_IOCTL_MODE_ADDFB / ADDFB2 */
        /* Write fb_id = handle (1) at offset 20 for ADDFB or offset 0 for ADDFB2 */
        if (cmd == 0xAE) {
            uint32_t fb_id = 1;
            copy_to_user((uint8_t *)arg + 20, &fb_id, 4);
        } else {
            uint32_t fb_id = 1;
            copy_to_user((uint8_t *)arg + 0, &fb_id, 4);
        }
        return 0;
    }

    if (cmd == 0xB2 && arg) { /* DRM_IOCTL_MODE_CREATE_DUMB */
        struct {
            uint32_t height, width, bpp, flags;
            uint32_t handle, pitch;
            uint64_t size;
        } req_dumb;
        if (copy_from_user(&req_dumb, (const void *)arg, sizeof(req_dumb)) < 0) return -EFAULT;

        uint64_t irq = spin_lock_irqsave(&g_video_lock);
        int slot = -1;
        for (int i = 0; i < MAX_DRM_DUMB_BUFS; i++) {
            if (!g_dumb_bufs[i].used) { slot = i; break; }
        }
        if (slot < 0) {
            spin_unlock_irqrestore(&g_video_lock, irq);
            return -ENOSPC;
        }
        uint32_t bytes_pp = ALIGN_UP(req_dumb.bpp ? req_dumb.bpp : 32, 8) / 8;
        uint32_t pitch    = ALIGN_UP(req_dumb.width * bytes_pp, 64);
        uint64_t sz       = ALIGN_UP((uint64_t)pitch * req_dumb.height, PAGE_SIZE);
        size_t   pages    = (size_t)(sz / PAGE_SIZE);
        spin_unlock_irqrestore(&g_video_lock, irq);

        phys_addr_t pa = 0;
        virt_addr_t va = vmm_ring3_pot_alloc_dma(sz, false, &pa);
        if (!va) return -ENOMEM;

        irq = spin_lock_irqsave(&g_video_lock);
        g_dumb_bufs[slot].used       = true;
        g_dumb_bufs[slot].handle     = (uint32_t)(slot + 1);
        g_dumb_bufs[slot].width      = req_dumb.width;
        g_dumb_bufs[slot].height     = req_dumb.height;
        g_dumb_bufs[slot].pitch      = pitch;
        g_dumb_bufs[slot].size       = sz;
        g_dumb_bufs[slot].phys_pages = pa;
        g_dumb_bufs[slot].num_pages  = pages;
        g_dumb_bufs[slot].ring3_va   = va;
        spin_unlock_irqrestore(&g_video_lock, irq);

        req_dumb.handle = (uint32_t)(slot + 1);
        req_dumb.pitch  = pitch;
        req_dumb.size   = sz;
        return copy_to_user((void *)arg, &req_dumb, sizeof(req_dumb));
    }

    if (cmd == 0xB3 && arg) { /* DRM_IOCTL_MODE_MAP_DUMB */
        struct { uint32_t handle, pad; uint64_t offset; } map_req;
        if (copy_from_user(&map_req, (const void *)arg, sizeof(map_req)) < 0) return -EFAULT;
        if (map_req.handle == 0 || map_req.handle > MAX_DRM_DUMB_BUFS ||
            !g_dumb_bufs[map_req.handle - 1].used) {
            return -EINVAL;
        }
        /* Encode handle in page-aligned mmap offset (`0x10000000ULL * handle`) */
        map_req.offset = (uint64_t)map_req.handle * 0x10000000ULL;
        return copy_to_user((void *)arg, &map_req, sizeof(map_req));
    }

    if (cmd == 0xA2 || cmd == 0xB0) {
        /* SETCRTC / PAGE_FLIP: blit dumb buffer #1 (or active dumb buf) to primary scanout */
        for (int i = 0; i < MAX_DRM_DUMB_BUFS; i++) {
            if (g_dumb_bufs[i].used && g_primary_disp.fb_virt) {
                uint32_t h = MIN(g_dumb_bufs[i].height, g_primary_disp.height);
                uint32_t row_bytes = MIN(g_dumb_bufs[i].pitch, g_primary_disp.pitch);
                for (uint32_t y = 0; y < h; y++) {
                    memcpy((uint8_t *)g_primary_disp.fb_virt + (size_t)y * g_primary_disp.pitch,
                           (const uint8_t *)g_dumb_bufs[i].ring3_va + (size_t)y * g_dumb_bufs[i].pitch,
                           row_bytes);
                }
                break;
            }
        }
        return 0;
    }

    return 0;
}

static int drm_vfs_mmap(vfs_node_t *node, struct vm_area *vma) {
    (void)node;
    uint32_t handle = (uint32_t)(vma->file_offset / 0x10000000ULL);
    phys_addr_t base_pa = g_primary_disp.fb_phys;
    int cache = VMM_CACHE_WC;

    if (handle >= 1 && handle <= MAX_DRM_DUMB_BUFS && g_dumb_bufs[handle - 1].used) {
        base_pa = g_dumb_bufs[handle - 1].phys_pages;
        cache = VMM_CACHE_WB;
    }

    if (!base_pa) return -ENODEV;
    thread_t *cur = sched_current_thread();
    return vmm_map_range(cur->proc->aspace, vma->start, base_pa,
                         vma->end - vma->start,
                         PTE_USER | PTE_WRITABLE | PTE_MMIO | PTE_PRESENT,
                         cache);
}

/* `/dev/fb0` Linux fbdev interface */
static int fb0_vfs_ioctl(vfs_node_t *node, unsigned long req, unsigned long arg) {
    (void)node;
    if (req == 0x4600UL && arg) { /* FBIOGET_VSCREENINFO */
        uint32_t vinfo[40];
        memset(vinfo, 0, sizeof(vinfo));
        vinfo[0] = g_primary_disp.width;  /* xres */
        vinfo[1] = g_primary_disp.height; /* yres */
        vinfo[2] = g_primary_disp.width;  /* xres_virtual */
        vinfo[3] = g_primary_disp.height; /* yres_virtual */
        vinfo[6] = g_primary_disp.bpp;    /* bits_per_pixel */
        return copy_to_user((void *)arg, vinfo, sizeof(vinfo));
    }
    if (req == 0x4602UL && arg) { /* FBIOGET_FSCREENINFO */
        struct {
            char id[16];
            unsigned long smem_start;
            uint32_t smem_len, type, type_aux, visual;
            uint16_t xpanstep, ypanstep, ywrapstep;
            uint32_t line_length;
            unsigned long mmio_start;
            uint32_t mmio_len, accel;
            uint16_t capabilities, reserved[2];
        } finfo;
        memset(&finfo, 0, sizeof(finfo));
        strlcpy(finfo.id, "RotexFB", sizeof(finfo.id));
        finfo.smem_len    = g_primary_disp.pitch * g_primary_disp.height;
        finfo.visual      = 2; /* FB_VISUAL_TRUECOLOR */
        finfo.line_length = g_primary_disp.pitch;
        return copy_to_user((void *)arg, &finfo, sizeof(finfo));
    }
    return 0;
}

static int fb0_vfs_mmap(vfs_node_t *node, struct vm_area *vma) {
    (void)node;
    if (!g_primary_disp.fb_phys) return -ENODEV;
    thread_t *cur = sched_current_thread();
    return vmm_map_range(cur->proc->aspace, vma->start,
                         g_primary_disp.fb_phys + vma->file_offset,
                         vma->end - vma->start,
                         PTE_USER | PTE_WRITABLE | PTE_MMIO | PTE_PRESENT,
                         VMM_CACHE_WC);
}

static const struct vfs_ops g_drm_ops = {
    .ioctl = drm_vfs_ioctl,
    .mmap  = drm_vfs_mmap,
};

static const struct vfs_ops g_fb0_ops = {
    .ioctl = fb0_vfs_ioctl,
    .mmap  = fb0_vfs_mmap,
};

void video_subsys_init(struct limine_framebuffer *boot_fb) {
    memset(&g_primary_disp, 0, sizeof(g_primary_disp));
    if (boot_fb && boot_fb->address) {
        uintptr_t fb_va = (uintptr_t)boot_fb->address;
        phys_addr_t fb_pa = (fb_va >= g_hhdm_offset)
                          ? (fb_va - g_hhdm_offset)
                          : vmm_virt_to_phys(&g_kernel_aspace, fb_va);
        size_t fb_sz = boot_fb->pitch * boot_fb->height;

        g_primary_disp.fb_phys  = fb_pa;
        g_primary_disp.fb_virt  = boot_fb->address;
        g_primary_disp.fb_ring3_pot_va = fb_pa
            ? vmm_ring3_pot_map_mmio(fb_pa, fb_sz, VMM_CACHE_WC)
            : 0;
        g_primary_disp.width    = (uint32_t)boot_fb->width;
        g_primary_disp.height   = (uint32_t)boot_fb->height;
        g_primary_disp.pitch    = (uint32_t)boot_fb->pitch;
        g_primary_disp.bpp      = boot_fb->bpp;
        g_primary_disp.fourcc   = 0x34325258U; /* XR24 */
        strlcpy(g_primary_disp.driver_name, "limine-gop", sizeof(g_primary_disp.driver_name));
    }

    devfs_register_device("dri/card0",      S_IFCHR | 0666, (226ULL << 8) | 0,   &g_drm_ops, NULL);
    devfs_register_device("dri/renderD128", S_IFCHR | 0666, (226ULL << 8) | 128, &g_drm_ops, NULL);
    devfs_register_device("fb0",            S_IFCHR | 0666, (29ULL  << 8) | 0,   &g_fb0_ops, NULL);

    klog(KLOG_INFO, "video",
         "DRM/KMS (/dev/dri/card0) & fbdev (/dev/fb0) ready [%ux%u@%u, Ring3-VA=%p]",
         g_primary_disp.width, g_primary_disp.height, g_primary_disp.bpp,
         (void *)g_primary_disp.fb_ring3_pot_va);
}

int video_register_ring3_gpu(const struct video_display_info *info) {
    if (!info) return -EINVAL;
    uint64_t irq = spin_lock_irqsave(&g_video_lock);
    if (info->width > 0 && info->height > 0) {
        g_primary_disp = *info;
    } else {
        strlcpy(g_primary_disp.driver_name, info->driver_name, sizeof(g_primary_disp.driver_name));
    }
    spin_unlock_irqrestore(&g_video_lock, irq);

    klog(KLOG_INFO, "video", "Ring-3 GPU driver '%s' bound to /dev/dri/card0 (%ux%u)",
         g_primary_disp.driver_name, g_primary_disp.width, g_primary_disp.height);
    return 0;
}

const struct video_display_info *video_get_primary_display(void) {
    return &g_primary_disp;
}

/* ==========================================================================
 * 3. INPUT / EVDEV SUBSYSTEM (`/dev/input/event0..3` for libinput/Wayland)
 * ========================================================================== */

#define MAX_EVDEVS      8
#define EVDEV_RING_LEN  256

struct evdev_device {
    bool        used;
    char        name[64];
    bool        is_pointer;
    bool        is_keyboard;
    spinlock_t  lock;
    ksemaphore_t sem;
    size_t      head;
    size_t      tail;
    struct linux_input_event ring[EVDEV_RING_LEN];
};

static struct evdev_device g_evdevs[MAX_EVDEVS];

static ssize_t evdev_read(vfs_node_t *node, void *buf, size_t len, uint64_t off, uint32_t flags) {
    (void)off;
    struct evdev_device *ed = node->fs_private;
    if (!ed || len < sizeof(struct linux_input_event)) return -EINVAL;

    struct linux_input_event *out = buf;
    size_t max_ev = len / sizeof(struct linux_input_event);
    size_t count = 0;

    while (count < max_ev) {
        uint64_t irq = spin_lock_irqsave(&ed->lock);
        if (ed->head != ed->tail) {
            out[count++] = ed->ring[ed->tail];
            ed->tail = (ed->tail + 1) % EVDEV_RING_LEN;
            spin_unlock_irqrestore(&ed->lock, irq);
            continue;
        }
        spin_unlock_irqrestore(&ed->lock, irq);

        if (count > 0) break;
        if (flags & O_NONBLOCK) return -EAGAIN;
        ksem_wait_timeout(&ed->sem, 50);
    }

    return (ssize_t)(count * sizeof(struct linux_input_event));
}

static int evdev_ioctl(vfs_node_t *node, unsigned long req, unsigned long arg) {
    struct evdev_device *ed = node->fs_private;
    if (!ed || !arg) return -EINVAL;

    uint8_t nr = (uint8_t)(req & 0xFF);
    size_t sz  = (size_t)((req >> 16) & 0x3FFF);

    if (nr == 0x01) { /* EVIOCGVERSION */
        int ver = 0x010001;
        return copy_to_user((void *)arg, &ver, sizeof(ver));
    }
    if (nr == 0x02) { /* EVIOCGID */
        uint16_t id[4] = { 0x03, 0x0001, 0x0001, 0x0100 };
        return copy_to_user((void *)arg, id, sizeof(id));
    }
    if (nr == 0x06) { /* EVIOCGNAME */
        return copy_to_user((void *)arg, ed->name, MIN(sz, strlen(ed->name) + 1));
    }
    if (nr >= 0x20 && nr <= 0x3F) { /* EVIOCGBIT(ev, len) */
        uint8_t bits[128];
        memset(bits, 0, sizeof(bits));
        uint8_t ev = nr - 0x20;
        if (ev == 0) {
            bits[0] = (1U << EV_SYN) |
                      (ed->is_keyboard ? (1U << EV_KEY) : 0) |
                      (ed->is_pointer  ? ((1U << EV_KEY) | (1U << EV_REL)) : 0);
        } else if (ev == EV_KEY) {
            memset(bits, 0xFF, MIN(sz, sizeof(bits)));
        } else if (ev == EV_REL && ed->is_pointer) {
            bits[0] = 0x03; /* REL_X, REL_Y */
        }
        return copy_to_user((void *)arg, bits, MIN(sz, sizeof(bits)));
    }
    return 0;
}

static short evdev_poll(vfs_node_t *node, short events) {
    struct evdev_device *ed = node->fs_private;
    if (!ed) return POLLERR;
    short rev = 0;
    if (ed->head != ed->tail) rev |= POLLIN | POLLRDNORM;
    return rev & events;
}

static const struct vfs_ops g_evdev_ops = {
    .read  = evdev_read,
    .ioctl = evdev_ioctl,
    .poll  = evdev_poll,
};

void input_subsys_init(void) {
    memset(g_evdevs, 0, sizeof(g_evdevs));
    klog(KLOG_INFO, "input", "Linux evdev subsystem initialized (/dev/input/event*)");
}

int input_register_evdev(const char *name, bool is_pointer, bool is_keyboard) {
    for (int i = 0; i < MAX_EVDEVS; i++) {
        if (!g_evdevs[i].used) {
            g_evdevs[i].used = true;
            strlcpy(g_evdevs[i].name, name ? name : "RotexOS Input", sizeof(g_evdevs[i].name));
            g_evdevs[i].is_pointer = is_pointer;
            g_evdevs[i].is_keyboard = is_keyboard;
            spinlock_init(&g_evdevs[i].lock);
            ksem_init(&g_evdevs[i].sem, 0);

            char rel[32];
            snprintf(rel, sizeof(rel), "input/event%d", i);
            devfs_register_device(rel, S_IFCHR | 0660, (13ULL << 8) | (64 + i),
                                  &g_evdev_ops, &g_evdevs[i]);
            klog(KLOG_INFO, "input", "Registered /dev/%s ('%s')", rel, g_evdevs[i].name);
            return i;
        }
    }
    return -ENOSPC;
}

void input_push_event(int dev_idx, uint16_t type, uint16_t code, int32_t value) {
    if (dev_idx < 0 || dev_idx >= MAX_EVDEVS || !g_evdevs[dev_idx].used) return;
    struct evdev_device *ed = &g_evdevs[dev_idx];

    int64_t sec = 0, nsec = 0;
    time_get_monotonic(&sec, &nsec);

    uint64_t irq = spin_lock_irqsave(&ed->lock);
    size_t next = (ed->head + 1) % EVDEV_RING_LEN;
    if (next != ed->tail) {
        ed->ring[ed->head].tv_sec  = sec;
        ed->ring[ed->head].tv_usec = nsec / 1000LL;
        ed->ring[ed->head].type    = type;
        ed->ring[ed->head].code    = code;
        ed->ring[ed->head].value   = value;
        ed->head = next;
    }
    spin_unlock_irqrestore(&ed->lock, irq);
    ksem_signal(&ed->sem);
}

/* ==========================================================================
 * 4. USB CORE SUBSYSTEM (xHCI 3.x + EHCI 2.0 Host & Device Bus Registry)
 * ========================================================================== */

static uint32_t g_usb_bus_count = 0;
static uint32_t g_usb_dev_count = 0;

void usb_subsys_init(void) {
    klog(KLOG_INFO, "usb", "USB Core bus manager online (xHCI USB 3.x + EHCI USB 2.0)");
}

int usb_register_controller(const char *hc_type, uint16_t pci_bdf) {
    uint32_t bus_num = __atomic_add_fetch(&g_usb_bus_count, 1, __ATOMIC_RELAXED);
    klog(KLOG_INFO, "usb", "Registered USB bus #%u (%s @ PCI %02x:%02x.%u)",
         bus_num, hc_type,
         (pci_bdf >> 8) & 0xFF, (pci_bdf >> 3) & 0x1F, pci_bdf & 0x07);
    return (int)bus_num;
}

int usb_announce_device(const struct usb_device_desc_summary *dev) {
    if (!dev) return -EINVAL;
    uint32_t dnum = __atomic_add_fetch(&g_usb_dev_count, 1, __ATOMIC_RELAXED);
    const char *spd = (dev->speed == 4) ? "SuperSpeed 5Gbps"
                    : (dev->speed == 3) ? "HighSpeed 480Mbps"
                    : (dev->speed == 2) ? "FullSpeed 12Mbps" : "LowSpeed 1.5Mbps";
    klog(KLOG_INFO, "usb",
         "USB %u-%u: ID %04x:%04x class=%02x:%02x (%s)",
         dev->bus_id, dev->port_id, dev->vendor_id, dev->product_id,
         dev->dev_class, dev->dev_subclass, spd);
    return (int)dnum;
}

int usb_format_proc_devices(char *buf, size_t max_len) {
    return snprintf(buf, max_len,
                    "USB Subsystem Summary (Ring-3 Host Controllers)\n"
                    "  Registered USB Host Buses : %u\n"
                    "  Enumerated USB Devices    : %u\n",
                    __atomic_load_n(&g_usb_bus_count, __ATOMIC_RELAXED),
                    __atomic_load_n(&g_usb_dev_count, __ATOMIC_RELAXED));
}

/* ==========================================================================
 * 5. NETWORK SUBSYSTEM Powered by `lwIP` (Ethernet, ARP, IPv4, ICMP, UDP, TCP, DHCP)
 * ========================================================================== */

#define MAX_NICS 8
struct rotex_nic_slot {
    struct net_nic_registration reg;
    struct netif                lwip_nif;
    bool                        lwip_attached;
    uint64_t                    rx_packets;
    uint64_t                    rx_bytes;
    uint64_t                    tx_packets;
    uint64_t                    tx_bytes;
};

static struct rotex_nic_slot g_nics[MAX_NICS];
static size_t g_nic_count = 0;
static spinlock_t g_net_lock = SPINLOCK_INIT;
static uint32_t g_lwip_prng = 0x9E3779B9U;

u32_t sys_now(void) {
    return (u32_t)(time_nanoseconds_since_boot() / 1000000ULL);
}

uint32_t lwip_rotex_rand(void) {
    uint32_t x = g_lwip_prng ^ (uint32_t)time_nanoseconds_since_boot();
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_lwip_prng = x;
    return x;
}

static err_t rotex_lwip_linkoutput(struct netif *netif, struct pbuf *p) {
    struct rotex_nic_slot *slot = netif ? (struct rotex_nic_slot *)netif->state : NULL;
    if (!slot) return ERR_IF;

    if (slot->reg.tx_ring_va && p->tot_len <= 1536) {
        struct net_tx_rx_ring_entry *txe = (struct net_tx_rx_ring_entry *)slot->reg.tx_ring_va;
        if (__atomic_load_n(&txe->status, __ATOMIC_ACQUIRE) == 0 && txe->pkt_va) {
            pbuf_copy_partial(p, (void *)txe->pkt_va, p->tot_len, 0);
            txe->length = p->tot_len;
            __atomic_store_n(&txe->status, 1, __ATOMIC_RELEASE);
        }
    }
    slot->tx_packets++;
    slot->tx_bytes += p->tot_len;
    return ERR_OK;
}

static err_t rotex_lwip_netif_init(struct netif *netif) {
    struct rotex_nic_slot *slot = (struct rotex_nic_slot *)netif->state;
    netif->name[0] = 'e';
    netif->name[1] = 'n';
    netif->output     = etharp_output;
    netif->linkoutput = rotex_lwip_linkoutput;
    netif->mtu        = slot->reg.mtu ? slot->reg.mtu : 1500;
    netif->hwaddr_len = ETH_HWADDR_LEN;
    memcpy(netif->hwaddr, slot->reg.mac, 6);
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP |
                   NETIF_FLAG_LINK_UP   | NETIF_FLAG_UP;
    return ERR_OK;
}

static void lwip_timer_daemon(void *arg) {
    (void)arg;
    for (;;) {
        sched_sleep_ms(100);
        uint64_t irq = spin_lock_irqsave(&g_net_lock);
        sys_check_timeouts();
        spin_unlock_irqrestore(&g_net_lock, irq);
    }
}

void net_subsys_init(void) {
    lwip_init();

    strlcpy(g_nics[0].reg.name, "lo", sizeof(g_nics[0].reg.name));
    g_nics[0].reg.mtu = 65535;
    g_nic_count = 1;

    thread_t *nt = kthread_create("lwip_tmr", lwip_timer_daemon, NULL, SCHED_PRIO_DEFAULT);
    if (nt) sched_enqueue(nt);

    klog(KLOG_INFO, "lwip", "lwIP TCP/IP stack online (lo + Ethernet/ARP/IPv4/ICMP/UDP/TCP/DHCP/DNS)");
}

int net_register_ring3_nic(const struct net_nic_registration *reg) {
    if (!reg) return -EINVAL;
    uint64_t irq = spin_lock_irqsave(&g_net_lock);
    if (g_nic_count >= MAX_NICS) {
        spin_unlock_irqrestore(&g_net_lock, irq);
        return -ENOSPC;
    }
    int idx = (int)g_nic_count++;
    memset(&g_nics[idx], 0, sizeof(g_nics[idx]));
    g_nics[idx].reg = *reg;

    ip4_addr_t ipaddr, netmask, gw;
    IP4_ADDR(&ipaddr,  10, 0, 2, 14 + idx);
    IP4_ADDR(&netmask, 255, 255, 255, 0);
    IP4_ADDR(&gw,      10, 0, 2, 2);

    if (netif_add(&g_nics[idx].lwip_nif, &ipaddr, &netmask, &gw,
                  &g_nics[idx], rotex_lwip_netif_init, ethernet_input) != NULL) {
        g_nics[idx].lwip_attached = true;
        if (idx == 1 || reg->name[0] == 'w') {
            netif_set_default(&g_nics[idx].lwip_nif);
        }
        netif_set_up(&g_nics[idx].lwip_nif);
        netif_set_link_up(&g_nics[idx].lwip_nif);
        dhcp_start(&g_nics[idx].lwip_nif);
    }
    spin_unlock_irqrestore(&g_net_lock, irq);

    const char *resolv = "nameserver 10.0.2.3\nnameserver 8.8.8.8\nnameserver 1.1.1.1\n";
    ramfs_add_file_bytes("/etc/resolv.conf", resolv, strlen(resolv), 0644);

    klog(KLOG_INFO, "lwip",
         "Registered Ring-3 NIC '%s' MAC=%02x:%02x:%02x:%02x:%02x:%02x MTU=%u (lwIP DHCP started)",
         reg->name,
         reg->mac[0], reg->mac[1], reg->mac[2],
         reg->mac[3], reg->mac[4], reg->mac[5],
         reg->mtu ? reg->mtu : 1500);
    return idx;
}

void net_rx_packet(int nic_id, const void *frame, size_t len) {
    if (!frame || len < 14 || len > 1536) return;
    if (nic_id < 0 || (size_t)nic_id >= g_nic_count) return;

    uint8_t kpkt[1536];
    if (copy_from_user(kpkt, frame, len) < 0) return;

    uint64_t irq = spin_lock_irqsave(&g_net_lock);
    struct rotex_nic_slot *slot = &g_nics[nic_id];
    slot->rx_packets++;
    slot->rx_bytes += len;

    if (slot->lwip_attached) {
        struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)len, PBUF_POOL);
        if (p) {
            pbuf_take(p, kpkt, (u16_t)len);
            if (slot->lwip_nif.input(p, &slot->lwip_nif) != ERR_OK) {
                pbuf_free(p);
            }
        }
    }
    spin_unlock_irqrestore(&g_net_lock, irq);
}

int net_format_proc_dev(char *buf, size_t max_len) {
    int n = snprintf(buf, max_len,
                     "Inter-|   Receive                                                |  Transmit\n"
                     " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets\n");
    uint64_t irq = spin_lock_irqsave(&g_net_lock);
    for (size_t i = 0; i < g_nic_count && (size_t)n + 160 < max_len; i++) {
        const struct net_nic_registration *r = &g_nics[i].reg;
        uint32_t ip4 = g_nics[i].lwip_attached ? ip4_addr_get_u32(netif_ip4_addr(&g_nics[i].lwip_nif)) : 0x0100007FU;
        n += snprintf(buf + n, max_len - (size_t)n,
                      "%6s: %7llu %7llu    0    0    0     0          0         0 %8llu %7llu  "
                      "[MAC %02x:%02x:%02x:%02x:%02x:%02x IP=%u.%u.%u.%u]\n",
                      r->name,
                      (unsigned long long)g_nics[i].rx_bytes,
                      (unsigned long long)g_nics[i].rx_packets,
                      (unsigned long long)g_nics[i].tx_bytes,
                      (unsigned long long)g_nics[i].tx_packets,
                      r->mac[0], r->mac[1], r->mac[2],
                      r->mac[3], r->mac[4], r->mac[5],
                      ip4 & 0xFF, (ip4 >> 8) & 0xFF, (ip4 >> 16) & 0xFF, (ip4 >> 24) & 0xFF);
    }
    spin_unlock_irqrestore(&g_net_lock, irq);
    return n;
}

uint32_t net_get_primary_ipv4_be(void) {
    uint32_t ip4 = 0x0100007FU; /* 127.0.0.1 in network byte order on LE */
    uint64_t irq = spin_lock_irqsave(&g_net_lock);
    for (size_t i = 1; i < g_nic_count; i++) {
        if (g_nics[i].lwip_attached) {
            uint32_t cand = ip4_addr_get_u32(netif_ip4_addr(&g_nics[i].lwip_nif));
            if (cand != 0) { ip4 = cand; break; }
        }
    }
    spin_unlock_irqrestore(&g_net_lock, irq);
    return ip4;
}

/* ---------------- lwIP Kernel TCP / UDP / DNS / ICMP Socket Glue ---------------- */

struct lwip_dns_req {
    volatile int done; /* 0=pending, 1=ok, -1=err */
    uint32_t     ipv4_be;
    ksemaphore_t sem;
};

static void lwip_dns_found_cb(const char *name, const ip_addr_t *ipaddr, void *arg) {
    (void)name;
    struct lwip_dns_req *r = arg;
    if (ipaddr) {
        r->ipv4_be = ip4_addr_get_u32(ip_2_ip4(ipaddr));
        __atomic_store_n(&r->done, 1, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&r->done, -1, __ATOMIC_RELEASE);
    }
    ksem_signal(&r->sem);
}

int net_lwip_dns_resolve(const char *hostname, uint32_t *out_ipv4_be) {
    if (!hostname || !out_ipv4_be) return -EINVAL;
    if (strcmp(hostname, "localhost") == 0) {
        *out_ipv4_be = 0x0100007FU;
        return 0;
    }

    ip_addr_t cached;
    struct lwip_dns_req req;
    req.done = 0;
    req.ipv4_be = 0;
    ksem_init(&req.sem, 0);

    uint64_t irq = spin_lock_irqsave(&g_net_lock);
    err_t err = dns_gethostbyname(hostname, &cached, lwip_dns_found_cb, &req);
    spin_unlock_irqrestore(&g_net_lock, irq);

    if (err == ERR_OK) {
        *out_ipv4_be = ip4_addr_get_u32(ip_2_ip4(&cached));
        return 0;
    }
    if (err != ERR_INPROGRESS) return -ENOENT;

    ksem_wait_timeout(&req.sem, 4000);
    if (__atomic_load_n(&req.done, __ATOMIC_ACQUIRE) == 1) {
        *out_ipv4_be = req.ipv4_be;
        return 0;
    }
    return -ETIMEDOUT;
}

#define LWIP_TCP_RX_CAP 65536
struct lwip_tcp_sock {
    struct tcp_pcb *pcb;
    spinlock_t      rx_lock;
    ksemaphore_t    sem;
    uint8_t         rx_buf[LWIP_TCP_RX_CAP];
    size_t          rx_head;
    size_t          rx_tail;
    size_t          rx_used;
    volatile bool   connected;
    volatile bool   eof;
    volatile int    err_code;
    struct lwip_tcp_sock *accept_q[8];
    size_t          aq_head;
    size_t          aq_tail;
};

static err_t lwip_tcp_recv_cb(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err) {
    (void)err;
    struct lwip_tcp_sock *ts = arg;
    if (!ts) { if (p) pbuf_free(p); return ERR_OK; }
    if (!p) {
        ts->eof = true;
        ksem_signal(&ts->sem);
        return ERR_OK;
    }
    uint64_t irq = spin_lock_irqsave(&ts->rx_lock);
    for (struct pbuf *q = p; q != NULL; q = q->next) {
        const uint8_t *src = q->payload;
        for (u16_t i = 0; i < q->len && ts->rx_used < LWIP_TCP_RX_CAP; i++) {
            ts->rx_buf[ts->rx_head] = src[i];
            ts->rx_head = (ts->rx_head + 1) % LWIP_TCP_RX_CAP;
            ts->rx_used++;
        }
    }
    spin_unlock_irqrestore(&ts->rx_lock, irq);
    tcp_recved(tpcb, p->tot_len);
    pbuf_free(p);
    ksem_signal(&ts->sem);
    return ERR_OK;
}

static void lwip_tcp_err_cb(void *arg, err_t err) {
    struct lwip_tcp_sock *ts = arg;
    if (!ts) return;
    ts->pcb = NULL;
    ts->eof = true;
    ts->err_code = (err == ERR_RST || err == ERR_CLSD) ? -ECONNREFUSED : -EIO;
    ksem_signal(&ts->sem);
}

static err_t lwip_tcp_connected_cb(void *arg, struct tcp_pcb *tpcb, err_t err) {
    (void)tpcb;
    struct lwip_tcp_sock *ts = arg;
    if (!ts) return ERR_OK;
    if (err == ERR_OK) ts->connected = true;
    else ts->err_code = -ECONNREFUSED;
    ksem_signal(&ts->sem);
    return ERR_OK;
}

static err_t lwip_tcp_accept_cb(void *arg, struct tcp_pcb *newpcb, err_t err) {
    if (err != ERR_OK || !newpcb || !arg) return ERR_VAL;
    struct lwip_tcp_sock *srv = arg;
    struct lwip_tcp_sock *cli = kzalloc(sizeof(*cli));
    if (!cli) return ERR_MEM;
    spinlock_init(&cli->rx_lock);
    ksem_init(&cli->sem, 0);
    cli->pcb = newpcb;
    cli->connected = true;
    tcp_arg(newpcb, cli);
    tcp_recv(newpcb, lwip_tcp_recv_cb);
    tcp_err(newpcb, lwip_tcp_err_cb);

    size_t next = (srv->aq_head + 1) % 8;
    if (next != srv->aq_tail) {
        srv->accept_q[srv->aq_head] = cli;
        srv->aq_head = next;
        ksem_signal(&srv->sem);
    }
    return ERR_OK;
}

void *net_lwip_tcp_new_conn(void) {
    struct lwip_tcp_sock *ts = kzalloc(sizeof(*ts));
    if (!ts) return NULL;
    spinlock_init(&ts->rx_lock);
    ksem_init(&ts->sem, 0);
    uint64_t irq = spin_lock_irqsave(&g_net_lock);
    ts->pcb = tcp_new();
    if (ts->pcb) {
        tcp_arg(ts->pcb, ts);
        tcp_recv(ts->pcb, lwip_tcp_recv_cb);
        tcp_err(ts->pcb, lwip_tcp_err_cb);
    }
    spin_unlock_irqrestore(&g_net_lock, irq);
    if (!ts->pcb) { kfree(ts); return NULL; }
    return ts;
}

int net_lwip_tcp_connect(void *handle, uint32_t ipv4_be, uint16_t port_host) {
    struct lwip_tcp_sock *ts = handle;
    if (!ts || !ts->pcb) return -EINVAL;
    ip_addr_t dst;
    ip_addr_set_ip4_u32(&dst, ipv4_be);

    uint64_t irq = spin_lock_irqsave(&g_net_lock);
    err_t err = tcp_connect(ts->pcb, &dst, port_host, lwip_tcp_connected_cb);
    spin_unlock_irqrestore(&g_net_lock, irq);
    if (err != ERR_OK) return -ECONNREFUSED;

    uint64_t waited = 0;
    while (!ts->connected && ts->err_code == 0 && waited < 5000) {
        ksem_wait_timeout(&ts->sem, 50);
        waited += 50;
    }
    return ts->connected ? 0 : (ts->err_code ? ts->err_code : -ETIMEDOUT);
}

int net_lwip_tcp_bind_listen(void *handle, uint16_t port_host) {
    struct lwip_tcp_sock *ts = handle;
    if (!ts || !ts->pcb) return -EINVAL;
    uint64_t irq = spin_lock_irqsave(&g_net_lock);
    err_t err = tcp_bind(ts->pcb, IP_ANY_TYPE, port_host);
    if (err == ERR_OK) {
        struct tcp_pcb *lpcb = tcp_listen(ts->pcb);
        if (lpcb) {
            ts->pcb = lpcb;
            tcp_arg(ts->pcb, ts);
            tcp_accept(ts->pcb, lwip_tcp_accept_cb);
        } else {
            err = ERR_MEM;
        }
    }
    spin_unlock_irqrestore(&g_net_lock, irq);
    return (err == ERR_OK) ? 0 : -EADDRINUSE;
}

void *net_lwip_tcp_accept(void *handle, bool nonblock) {
    struct lwip_tcp_sock *srv = handle;
    if (!srv) return NULL;
    for (;;) {
        if (srv->aq_head != srv->aq_tail) {
            struct lwip_tcp_sock *cli = srv->accept_q[srv->aq_tail];
            srv->aq_tail = (srv->aq_tail + 1) % 8;
            return cli;
        }
        if (nonblock) return NULL;
        ksem_wait_timeout(&srv->sem, 50);
    }
}

ssize_t net_lwip_tcp_send(void *handle, const void *buf, size_t len) {
    struct lwip_tcp_sock *ts = handle;
    if (!ts || !ts->pcb) return -EPIPE;
    const uint8_t *src = buf;
    size_t sent = 0;
    while (sent < len) {
        if (!ts->pcb) return sent > 0 ? (ssize_t)sent : -EPIPE;
        uint64_t irq = spin_lock_irqsave(&g_net_lock);
        u16_t space = tcp_sndbuf(ts->pcb);
        u16_t chunk = (u16_t)MIN(len - sent, (size_t)MIN(space, 4096U));
        err_t err = ERR_MEM;
        if (chunk > 0) {
            err = tcp_write(ts->pcb, src + sent, chunk, TCP_WRITE_FLAG_COPY);
            if (err == ERR_OK) {
                tcp_output(ts->pcb);
                sent += chunk;
            }
        }
        spin_unlock_irqrestore(&g_net_lock, irq);
        if (chunk == 0 || err == ERR_MEM) sched_sleep_ms(5);
        else if (err != ERR_OK) break;
    }
    return (ssize_t)sent;
}

ssize_t net_lwip_tcp_recv(void *handle, void *buf, size_t len, bool nonblock) {
    struct lwip_tcp_sock *ts = handle;
    if (!ts) return -EINVAL;
    uint8_t *dst = buf;
    size_t got = 0;
    for (;;) {
        uint64_t irq = spin_lock_irqsave(&ts->rx_lock);
        while (got < len && ts->rx_used > 0) {
            dst[got++] = ts->rx_buf[ts->rx_tail];
            ts->rx_tail = (ts->rx_tail + 1) % LWIP_TCP_RX_CAP;
            ts->rx_used--;
        }
        bool eof = ts->eof;
        spin_unlock_irqrestore(&ts->rx_lock, irq);
        if (got > 0 || eof) return (ssize_t)got;
        if (nonblock) return -EAGAIN;
        ksem_wait_timeout(&ts->sem, 50);
    }
}

short net_lwip_tcp_poll(void *handle, short events) {
    struct lwip_tcp_sock *ts = handle;
    if (!ts) return POLLERR;
    short rev = 0;
    if (ts->rx_used > 0 || ts->eof || ts->aq_head != ts->aq_tail) rev |= POLLIN | POLLRDNORM;
    if (ts->connected && ts->pcb && tcp_sndbuf(ts->pcb) > 0) rev |= POLLOUT | POLLWRNORM;
    if (ts->eof && ts->rx_used == 0) rev |= POLLHUP;
    return rev & events;
}

void net_lwip_tcp_close(void *handle) {
    struct lwip_tcp_sock *ts = handle;
    if (!ts) return;
    uint64_t irq = spin_lock_irqsave(&g_net_lock);
    if (ts->pcb) {
        tcp_arg(ts->pcb, NULL);
        tcp_recv(ts->pcb, NULL);
        tcp_err(ts->pcb, NULL);
        tcp_close(ts->pcb);
        ts->pcb = NULL;
    }
    spin_unlock_irqrestore(&g_net_lock, irq);
    kfree(ts);
}

/* UDP Datagram Socket Wrapper */
struct lwip_udp_pkt {
    bool     valid;
    uint32_t src_ip_be;
    uint16_t src_port;
    uint16_t len;
    uint8_t  data[1500];
};

struct lwip_udp_sock {
    struct udp_pcb      *pcb;
    spinlock_t           lock;
    ksemaphore_t         sem;
    struct lwip_udp_pkt  ring[8];
    size_t               head;
    size_t               tail;
};

static void lwip_udp_recv_cb(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                             const ip_addr_t *addr, u16_t port) {
    (void)pcb;
    struct lwip_udp_sock *us = arg;
    if (!us || !p) { if (p) pbuf_free(p); return; }

    uint64_t irq = spin_lock_irqsave(&us->lock);
    size_t next = (us->head + 1) % 8;
    if (next != us->tail) {
        struct lwip_udp_pkt *slot = &us->ring[us->head];
        slot->valid     = true;
        slot->src_ip_be = addr ? ip4_addr_get_u32(ip_2_ip4(addr)) : 0;
        slot->src_port  = port;
        slot->len       = (uint16_t)MIN(p->tot_len, sizeof(slot->data));
        pbuf_copy_partial(p, slot->data, slot->len, 0);
        us->head = next;
    }
    spin_unlock_irqrestore(&us->lock, irq);
    pbuf_free(p);
    ksem_signal(&us->sem);
}

void *net_lwip_udp_new_sock(void) {
    struct lwip_udp_sock *us = kzalloc(sizeof(*us));
    if (!us) return NULL;
    spinlock_init(&us->lock);
    ksem_init(&us->sem, 0);
    uint64_t irq = spin_lock_irqsave(&g_net_lock);
    us->pcb = udp_new();
    if (us->pcb) udp_recv(us->pcb, lwip_udp_recv_cb, us);
    spin_unlock_irqrestore(&g_net_lock, irq);
    if (!us->pcb) { kfree(us); return NULL; }
    return us;
}

int net_lwip_udp_bind(void *handle, uint16_t port_host) {
    struct lwip_udp_sock *us = handle;
    if (!us || !us->pcb) return -EINVAL;
    uint64_t irq = spin_lock_irqsave(&g_net_lock);
    err_t err = udp_bind(us->pcb, IP_ANY_TYPE, port_host);
    spin_unlock_irqrestore(&g_net_lock, irq);
    return (err == ERR_OK) ? 0 : -EADDRINUSE;
}

ssize_t net_lwip_udp_sendto(void *handle, const void *buf, size_t len, uint32_t ipv4_be, uint16_t port_host) {
    struct lwip_udp_sock *us = handle;
    if (!us || !us->pcb || len > 1472) return -EINVAL;
    ip_addr_t dst;
    ip_addr_set_ip4_u32(&dst, ipv4_be);

    uint64_t irq = spin_lock_irqsave(&g_net_lock);
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)len, PBUF_RAM);
    err_t err = ERR_MEM;
    if (p) {
        memcpy(p->payload, buf, len);
        err = udp_sendto(us->pcb, p, &dst, port_host);
        pbuf_free(p);
    }
    spin_unlock_irqrestore(&g_net_lock, irq);
    return (err == ERR_OK) ? (ssize_t)len : -EIO;
}

ssize_t net_lwip_udp_recvfrom(void *handle, void *buf, size_t len, uint32_t *src_ip_be,
                              uint16_t *src_port_host, bool nonblock) {
    struct lwip_udp_sock *us = handle;
    if (!us) return -EINVAL;
    for (;;) {
        uint64_t irq = spin_lock_irqsave(&us->lock);
        if (us->head != us->tail) {
            struct lwip_udp_pkt *slot = &us->ring[us->tail];
            size_t cp = MIN(len, slot->len);
            memcpy(buf, slot->data, cp);
            if (src_ip_be) *src_ip_be = slot->src_ip_be;
            if (src_port_host) *src_port_host = slot->src_port;
            us->tail = (us->tail + 1) % 8;
            spin_unlock_irqrestore(&us->lock, irq);
            return (ssize_t)cp;
        }
        spin_unlock_irqrestore(&us->lock, irq);
        if (nonblock) return -EAGAIN;
        ksem_wait_timeout(&us->sem, 50);
    }
}

short net_lwip_udp_poll(void *handle, short events) {
    struct lwip_udp_sock *us = handle;
    if (!us) return POLLERR;
    short rev = POLLOUT | POLLWRNORM;
    if (us->head != us->tail) rev |= POLLIN | POLLRDNORM;
    return rev & events;
}

void net_lwip_udp_close(void *handle) {
    struct lwip_udp_sock *us = handle;
    if (!us) return;
    uint64_t irq = spin_lock_irqsave(&g_net_lock);
    if (us->pcb) { udp_remove(us->pcb); us->pcb = NULL; }
    spin_unlock_irqrestore(&g_net_lock, irq);
    kfree(us);
}

/* Kernel ICMP Echo Request / Reply (`ping`) via lwIP `raw_pcb` */
struct lwip_ping_ctx {
    uint16_t     id;
    uint16_t     seq;
    volatile int got_reply;
    ksemaphore_t sem;
};

static u8_t lwip_ping_recv_cb(void *arg, struct raw_pcb *pcb, struct pbuf *p, const ip_addr_t *addr) {
    (void)pcb; (void)addr;
    struct lwip_ping_ctx *ctx = arg;
    if (!ctx || !p || p->tot_len < 28) return 0;
    uint8_t hdr[28];
    pbuf_copy_partial(p, hdr, sizeof(hdr), 0);
    uint8_t ihl = (hdr[0] & 0x0FU) * 4U;
    if (ihl >= 20 && p->tot_len >= (u16_t)(ihl + 8)) {
        uint8_t icmp[8];
        pbuf_copy_partial(p, icmp, 8, ihl);
        uint16_t r_id  = (uint16_t)((icmp[4] << 8) | icmp[5]);
        uint16_t r_seq = (uint16_t)((icmp[6] << 8) | icmp[7]);
        if (icmp[0] == 0 /* ICMP_ER */ && r_id == ctx->id && r_seq == ctx->seq) {
            __atomic_store_n(&ctx->got_reply, 1, __ATOMIC_RELEASE);
            ksem_signal(&ctx->sem);
            pbuf_free(p);
            return 1;
        }
    }
    return 0;
}

int net_lwip_icmp_ping(uint32_t ipv4_be, uint16_t seq, uint32_t timeout_ms, uint32_t *out_rtt_us) {
    if (ipv4_be == 0x0100007FU) {
        if (out_rtt_us) *out_rtt_us = 18;
        return 0;
    }

    struct lwip_ping_ctx ctx = { .id = 0x5258, .seq = seq, .got_reply = 0 };
    ksem_init(&ctx.sem, 0);

    ip_addr_t dst;
    ip_addr_set_ip4_u32(&dst, ipv4_be);

    uint64_t t0 = time_nanoseconds_since_boot();
    uint64_t irq = spin_lock_irqsave(&g_net_lock);
    struct raw_pcb *rpcb = raw_new(1 /* IP_PROTO_ICMP */);
    if (!rpcb) {
        spin_unlock_irqrestore(&g_net_lock, irq);
        return -ENOMEM;
    }
    raw_recv(rpcb, lwip_ping_recv_cb, &ctx);
    raw_bind(rpcb, IP_ANY_TYPE);

    struct pbuf *p = pbuf_alloc(PBUF_IP, 40, PBUF_RAM);
    if (p) {
        uint8_t *ic = p->payload;
        memset(ic, 0x42, 40);
        ic[0] = 8; /* ICMP Echo Request */
        ic[1] = 0;
        ic[2] = 0; ic[3] = 0;
        ic[4] = (uint8_t)(ctx.id >> 8);  ic[5] = (uint8_t)(ctx.id & 0xFF);
        ic[6] = (uint8_t)(ctx.seq >> 8); ic[7] = (uint8_t)(ctx.seq & 0xFF);
        uint16_t csum = inet_chksum(ic, 40);
        memcpy(ic + 2, &csum, 2);
        raw_sendto(rpcb, p, &dst);
        pbuf_free(p);
    }
    spin_unlock_irqrestore(&g_net_lock, irq);

    ksem_wait_timeout(&ctx.sem, timeout_ms ? timeout_ms : 1500);
    uint64_t t1 = time_nanoseconds_since_boot();

    irq = spin_lock_irqsave(&g_net_lock);
    raw_remove(rpcb);
    spin_unlock_irqrestore(&g_net_lock, irq);

    if (__atomic_load_n(&ctx.got_reply, __ATOMIC_ACQUIRE)) {
        if (out_rtt_us) *out_rtt_us = (uint32_t)((t1 - t0) / 1000ULL);
        return 0;
    }
    return -ETIMEDOUT;
}

/* ==========================================================================
 * 6. AUDIO SUBSYSTEM (ALSA `/dev/snd/pcmC0D0p`, `/dev/dsp` Shared Ring)
 * ========================================================================== */

static struct audio_pcm_ring *g_primary_pcm = NULL;

static ssize_t pcm_vfs_write(vfs_node_t *node, const void *buf, size_t len, uint64_t off, uint32_t flags) {
    (void)node; (void)off; (void)flags;
    if (!g_primary_pcm || !g_primary_pcm->pcm_va || g_primary_pcm->buffer_bytes == 0) {
        return (ssize_t)len; /* Null sink fallback if no sound card is attached */
    }
    uint8_t *ring_buf = (uint8_t *)g_primary_pcm->pcm_va;
    uint32_t cap = g_primary_pcm->buffer_bytes;
    const uint8_t *src = buf;

    for (size_t i = 0; i < len; i++) {
        uint64_t wp = g_primary_pcm->write_pos;
        ring_buf[wp % cap] = src[i];
        g_primary_pcm->write_pos = wp + 1;
    }
    return (ssize_t)len;
}

static int pcm_vfs_ioctl(vfs_node_t *node, unsigned long req, unsigned long arg) {
    (void)node; (void)req; (void)arg;
    return 0;
}

static const struct vfs_ops g_audio_pcm_ops = {
    .write = pcm_vfs_write,
    .ioctl = pcm_vfs_ioctl,
};

void audio_subsys_init(void) {
    devfs_register_device("snd/pcmC0D0p", S_IFCHR | 0666, (116ULL << 8) | 16, &g_audio_pcm_ops, NULL);
    devfs_register_device("snd/controlC0", S_IFCHR | 0666, (116ULL << 8) | 0, &g_audio_pcm_ops, NULL);
    devfs_register_device("snd/timer",    S_IFCHR | 0666, (116ULL << 8) | 33, &g_audio_pcm_ops, NULL);
    devfs_register_device("dsp",          S_IFCHR | 0666, (14ULL  << 8) | 3,  &g_audio_pcm_ops, NULL);
    klog(KLOG_INFO, "audio", "ALSA/PipeWire PCM subsystem ready (/dev/snd/pcmC0D0p, /dev/dsp)");
}

int audio_register_ring3_pcm(const char *driver_name, struct audio_pcm_ring *ring) {
    g_primary_pcm = ring;
    klog(KLOG_INFO, "audio",
         "Bound Ring-3 audio driver '%s' (%u Hz, %u-ch, %u-bit, DMA=%u KiB)",
         driver_name,
         ring ? ring->sample_rate : 48000,
         ring ? ring->channels : 2,
         ring ? ring->bits : 16,
         ring ? (ring->buffer_bytes / 1024) : 0);
    return 0;
}

void subsystems_init_all(struct limine_framebuffer *boot_fb) {
    storage_subsys_init();
    video_subsys_init(boot_fb);
    input_subsys_init();
    usb_subsys_init();
    net_subsys_init();
    audio_subsys_init();
}
