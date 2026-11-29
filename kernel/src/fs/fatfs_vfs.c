/*
 * RotexOS - FAT12 / FAT16 / FAT32 / exFAT VFS Driver Powered by ELM-ChaN `FatFs`!
 *
 * Enables seamless R/W mounting of UEFI System Partitions (`/boot/efi`),
 * RotexOS USB boot media, and external FAT32/exFAT flash drives!
 */

#include <fs/vfs.h>
#include <subsys/subsys.h>
#include <mm/heap.h>
#include <rotex/string.h>
#include <rotex/klog.h>
#include <ff.h>
#include <diskio.h>

struct fatfs_vol {
    bool            used;
    BYTE            pdrv;
    char            drv_prefix[8]; /* e.g., "0:" */
    block_device_t *bdev;
    FATFS           fat;
    kmutex_t        mtx;
};

struct fatfs_vnode_priv {
    struct fatfs_vol *vol;
    char              ff_path[VFS_PATH_MAX]; /* e.g., "0:/EFI/BOOT/BOOTX64.EFI" */
};

static struct fatfs_vol g_fat_vols[FF_VOLUMES];
static uint32_t g_fat_next_ino = 1000;
static struct vfs_ops g_fatfs_ops;

/* ==========================================================================
 * FatFs Dynamic Heap & `diskio.h` Block Hooks
 * ========================================================================== */

void *ff_memalloc(UINT msize) {
    return kmalloc((size_t)msize);
}

void ff_memfree(void *mblock) {
    kfree(mblock);
}

DSTATUS disk_initialize(BYTE pdrv) {
    if (pdrv >= FF_VOLUMES || !g_fat_vols[pdrv].bdev) return STA_NOINIT;
    return 0;
}

DSTATUS disk_status(BYTE pdrv) {
    if (pdrv >= FF_VOLUMES || !g_fat_vols[pdrv].bdev) return STA_NOINIT;
    return 0;
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count) {
    if (pdrv >= FF_VOLUMES || !g_fat_vols[pdrv].bdev) return RES_PARERR;
    if (count == 0) return RES_OK;
    int rc = storage_rw_sectors(g_fat_vols[pdrv].bdev, false,
                                (uint64_t)sector, (uint32_t)count, buff);
    return (rc == 0) ? RES_OK : RES_ERROR;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count) {
    if (pdrv >= FF_VOLUMES || !g_fat_vols[pdrv].bdev) return RES_PARERR;
    if (count == 0) return RES_OK;
    int rc = storage_rw_sectors(g_fat_vols[pdrv].bdev, true,
                                (uint64_t)sector, (uint32_t)count, (void *)buff);
    return (rc == 0) ? RES_OK : RES_ERROR;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff) {
    if (pdrv >= FF_VOLUMES || !g_fat_vols[pdrv].bdev) return RES_PARERR;
    block_device_t *bd = g_fat_vols[pdrv].bdev;
    switch (cmd) {
        case CTRL_SYNC:
            return RES_OK;
        case GET_SECTOR_COUNT:
            if (buff) *(LBA_t *)buff = (LBA_t)bd->total_sectors;
            return RES_OK;
        case GET_SECTOR_SIZE:
            if (buff) *(WORD *)buff = (WORD)bd->sector_size;
            return RES_OK;
        case GET_BLOCK_SIZE:
            if (buff) *(DWORD *)buff = 1;
            return RES_OK;
        default:
            return RES_PARERR;
    }
}

/* ==========================================================================
 * VFS Node Helpers & Operations
 * ========================================================================== */

static void fat_join_path(char *out, size_t out_sz, const char *parent, const char *name) {
    size_t pl = strlen(parent);
    if (pl > 0 && (parent[pl - 1] == '/' || parent[pl - 1] == ':')) {
        snprintf(out, out_sz, "%s%s", parent, name);
    } else {
        snprintf(out, out_sz, "%s/%s", parent, name);
    }
}

static vfs_node_t *fatfs_make_vnode(struct fatfs_vol *vol, const char *ff_path,
                                    const char *leaf_name, bool is_root) {
    mode_t mode = S_IFDIR | 0755;
    uint64_t fsize = 0;

    if (!is_root) {
        FILINFO fno;
        memset(&fno, 0, sizeof(fno));
        kmutex_lock(&vol->mtx);
        FRESULT fr = f_stat(ff_path, &fno);
        kmutex_unlock(&vol->mtx);
        if (fr != FR_OK) return NULL;

        if (fno.fattrib & AM_DIR) {
            mode = S_IFDIR | 0755;
        } else {
            mode  = S_IFREG | 0755;
            fsize = (uint64_t)fno.fsize;
        }
    }

    vfs_node_t *vn = kzalloc(sizeof(*vn));
    struct fatfs_vnode_priv *priv = kzalloc(sizeof(*priv));
    if (!vn || !priv) {
        kfree(vn);
        kfree(priv);
        return NULL;
    }

    priv->vol = vol;
    strlcpy(priv->ff_path, ff_path, sizeof(priv->ff_path));

    strlcpy(vn->name, leaf_name ? leaf_name : "", sizeof(vn->name));
    vn->ino        = __atomic_add_fetch(&g_fat_next_ino, 1, __ATOMIC_RELAXED);
    vn->mode       = mode;
    vn->size       = fsize;
    vn->ops        = &g_fatfs_ops;
    vn->fs_private = priv;
    vn->refcount   = 1;
    spinlock_init(&vn->lock);
    list_init(&vn->children);
    list_init(&vn->sibling);
    return vn;
}

static ssize_t fatfs_vop_read(vfs_node_t *node, void *buf, size_t len,
                              uint64_t offset, uint32_t flags) {
    (void)flags;
    struct fatfs_vnode_priv *priv = node ? node->fs_private : NULL;
    if (!priv || !priv->vol) return -EIO;
    if (S_ISDIR(node->mode)) return -EISDIR;
    if (len == 0) return 0;

    FIL *fp = kzalloc(sizeof(*fp));
    if (!fp) return -ENOMEM;

    kmutex_lock(&priv->vol->mtx);
    FRESULT fr = f_open(fp, priv->ff_path, FA_READ);
    if (fr != FR_OK) {
        kmutex_unlock(&priv->vol->mtx);
        kfree(fp);
        return -ENOENT;
    }
    if (offset >= f_size(fp)) {
        f_close(fp);
        kmutex_unlock(&priv->vol->mtx);
        kfree(fp);
        return 0;
    }
    f_lseek(fp, (FSIZE_t)offset);
    UINT br = 0;
    fr = f_read(fp, buf, (UINT)MIN(len, 0x7FFFFFFFULL), &br);
    f_close(fp);
    kmutex_unlock(&priv->vol->mtx);
    kfree(fp);

    return (fr == FR_OK) ? (ssize_t)br : -EIO;
}

static ssize_t fatfs_vop_write(vfs_node_t *node, const void *buf, size_t len,
                               uint64_t offset, uint32_t flags) {
    (void)flags;
    struct fatfs_vnode_priv *priv = node ? node->fs_private : NULL;
    if (!priv || !priv->vol) return -EIO;
    if (S_ISDIR(node->mode)) return -EISDIR;
    if (len == 0) return 0;

    FIL *fp = kzalloc(sizeof(*fp));
    if (!fp) return -ENOMEM;

    kmutex_lock(&priv->vol->mtx);
    FRESULT fr = f_open(fp, priv->ff_path, FA_WRITE | FA_READ);
    if (fr != FR_OK) {
        kmutex_unlock(&priv->vol->mtx);
        kfree(fp);
        return -EIO;
    }
    f_lseek(fp, (FSIZE_t)offset);
    UINT bw = 0;
    fr = f_write(fp, buf, (UINT)MIN(len, 0x7FFFFFFFULL), &bw);
    if (fr == FR_OK && f_size(fp) > node->size) {
        node->size = (uint64_t)f_size(fp);
    }
    f_close(fp);
    kmutex_unlock(&priv->vol->mtx);
    kfree(fp);

    return (fr == FR_OK) ? (ssize_t)bw : -EIO;
}

static int fatfs_vop_readdir(vfs_node_t *dir, size_t index, struct vfs_dirent *out) {
    struct fatfs_vnode_priv *priv = dir ? dir->fs_private : NULL;
    if (!priv || !priv->vol || !S_ISDIR(dir->mode)) return -ENOTDIR;

    DIR *dp = kzalloc(sizeof(*dp));
    FILINFO *fno = kzalloc(sizeof(*fno));
    if (!dp || !fno) {
        kfree(dp);
        kfree(fno);
        return -ENOMEM;
    }

    kmutex_lock(&priv->vol->mtx);
    FRESULT fr = f_opendir(dp, priv->ff_path);
    if (fr != FR_OK) {
        kmutex_unlock(&priv->vol->mtx);
        kfree(dp);
        kfree(fno);
        return -EIO;
    }

    size_t cur = 0;
    int rc = -ENOENT;
    for (;;) {
        fr = f_readdir(dp, fno);
        if (fr != FR_OK || fno->fname[0] == '\0') break;
        if (strcmp(fno->fname, ".") == 0 || strcmp(fno->fname, "..") == 0) continue;
        if (cur == index) {
            out->ino  = 1000 + (ino_t)cur;
            out->type = (fno->fattrib & AM_DIR) ? 4 : 8;
            strlcpy(out->name, fno->fname, sizeof(out->name));
            rc = 0;
            break;
        }
        cur++;
    }

    f_closedir(dp);
    kmutex_unlock(&priv->vol->mtx);
    kfree(dp);
    kfree(fno);
    return rc;
}

static vfs_node_t *fatfs_vop_lookup(vfs_node_t *dir, const char *name) {
    struct fatfs_vnode_priv *priv = dir ? dir->fs_private : NULL;
    if (!priv || !priv->vol || !S_ISDIR(dir->mode) || !name) return NULL;

    uint64_t irq = spin_lock_irqsave(&dir->lock);
    vfs_node_t *child;
    list_for_each_entry(child, &dir->children, sibling) {
        if (strcasecmp(child->name, name) == 0) {
            spin_unlock_irqrestore(&dir->lock, irq);
            return child;
        }
    }
    spin_unlock_irqrestore(&dir->lock, irq);

    char child_path[VFS_PATH_MAX];
    fat_join_path(child_path, sizeof(child_path), priv->ff_path, name);

    vfs_node_t *vn = fatfs_make_vnode(priv->vol, child_path, name, false);
    if (!vn) return NULL;

    vn->parent = dir;
    irq = spin_lock_irqsave(&dir->lock);
    list_add_tail(&vn->sibling, &dir->children);
    spin_unlock_irqrestore(&dir->lock, irq);
    return vn;
}

static int fatfs_vop_create(vfs_node_t *dir, const char *name, mode_t mode, vfs_node_t **out) {
    (void)mode;
    struct fatfs_vnode_priv *priv = dir ? dir->fs_private : NULL;
    if (!priv || !priv->vol || !S_ISDIR(dir->mode) || !name) return -ENOTDIR;

    char child_path[VFS_PATH_MAX];
    fat_join_path(child_path, sizeof(child_path), priv->ff_path, name);

    FIL *fp = kzalloc(sizeof(*fp));
    if (!fp) return -ENOMEM;

    kmutex_lock(&priv->vol->mtx);
    FRESULT fr = f_open(fp, child_path, FA_WRITE | FA_CREATE_ALWAYS);
    if (fr == FR_OK) f_close(fp);
    kmutex_unlock(&priv->vol->mtx);
    kfree(fp);
    if (fr != FR_OK) return -EIO;

    vfs_node_t *vn = fatfs_make_vnode(priv->vol, child_path, name, false);
    if (!vn) return -EIO;
    vn->parent = dir;
    uint64_t irq = spin_lock_irqsave(&dir->lock);
    list_add_tail(&vn->sibling, &dir->children);
    spin_unlock_irqrestore(&dir->lock, irq);
    if (out) *out = vn;
    return 0;
}

static int fatfs_vop_mkdir(vfs_node_t *dir, const char *name, mode_t mode, vfs_node_t **out) {
    (void)mode;
    struct fatfs_vnode_priv *priv = dir ? dir->fs_private : NULL;
    if (!priv || !priv->vol || !S_ISDIR(dir->mode) || !name) return -ENOTDIR;

    char child_path[VFS_PATH_MAX];
    fat_join_path(child_path, sizeof(child_path), priv->ff_path, name);

    kmutex_lock(&priv->vol->mtx);
    FRESULT fr = f_mkdir(child_path);
    kmutex_unlock(&priv->vol->mtx);
    if (fr != FR_OK) return -EIO;

    vfs_node_t *vn = fatfs_make_vnode(priv->vol, child_path, name, false);
    if (!vn) return -EIO;
    vn->parent = dir;
    uint64_t irq = spin_lock_irqsave(&dir->lock);
    list_add_tail(&vn->sibling, &dir->children);
    spin_unlock_irqrestore(&dir->lock, irq);
    if (out) *out = vn;
    return 0;
}

static int fatfs_vop_unlink(vfs_node_t *dir, const char *name) {
    struct fatfs_vnode_priv *priv = dir ? dir->fs_private : NULL;
    if (!priv || !priv->vol || !S_ISDIR(dir->mode) || !name) return -ENOTDIR;

    char child_path[VFS_PATH_MAX];
    fat_join_path(child_path, sizeof(child_path), priv->ff_path, name);

    kmutex_lock(&priv->vol->mtx);
    FRESULT fr = f_unlink(child_path);
    kmutex_unlock(&priv->vol->mtx);
    return (fr == FR_OK) ? 0 : -ENOENT;
}

static short fatfs_vop_poll(vfs_node_t *n, short ev) {
    (void)n;
    return ev & (POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM);
}

static struct vfs_ops g_fatfs_ops = {
    .read    = fatfs_vop_read,
    .write   = fatfs_vop_write,
    .readdir = fatfs_vop_readdir,
    .lookup  = fatfs_vop_lookup,
    .create  = fatfs_vop_create,
    .mkdir   = fatfs_vop_mkdir,
    .unlink  = fatfs_vop_unlink,
    .poll    = fatfs_vop_poll,
};

int fat_try_mount(block_device_t *bdev, const char *mount_path) {
    if (!bdev || !mount_path || bdev->sector_size != 512 || bdev->total_sectors < 64) {
        return -EINVAL;
    }

    /* Quick BPB signature check (`0x55 0xAA` at sector 0 + valid FAT/exFAT jump opcode) */
    uint8_t bpb[512];
    if (storage_rw_sectors(bdev, false, 0, 1, bpb) < 0) return -EIO;
    if (bpb[510] != 0x55 || bpb[511] != 0xAA) return -EINVAL;
    if (bpb[0] != 0xEB && bpb[0] != 0xE9) return -EINVAL;
    /* Reject MBR partition tables (avoid mounting whole disk LBA 0 as superfloppy if GPT/MBR) */
    if (memcmp(bpb + 0x36, "FAT", 3) != 0 &&
        memcmp(bpb + 0x52, "FAT32", 5) != 0 &&
        memcmp(bpb + 0x03, "EXFAT   ", 8) != 0) {
        return -EINVAL;
    }

    int slot = -1;
    for (int i = 0; i < FF_VOLUMES; i++) {
        if (!g_fat_vols[i].used) { slot = i; break; }
    }
    if (slot < 0) return -ENOSPC;

    struct fatfs_vol *vol = &g_fat_vols[slot];
    memset(vol, 0, sizeof(*vol));
    vol->pdrv = (BYTE)slot;
    vol->bdev = bdev;
    kmutex_init(&vol->mtx);
    snprintf(vol->drv_prefix, sizeof(vol->drv_prefix), "%d:", slot);

    FRESULT fr = f_mount(&vol->fat, vol->drv_prefix, 1 /* mount immediately */);
    if (fr != FR_OK) {
        vol->bdev = NULL;
        return -EINVAL;
    }

    vol->used = true;
    char root_ff[16];
    snprintf(root_ff, sizeof(root_ff), "%d:/", slot);

    vfs_node_t *fat_root = fatfs_make_vnode(vol, root_ff, "", true);
    if (!fat_root) {
        f_unmount(vol->drv_prefix);
        vol->used = false;
        vol->bdev = NULL;
        return -EIO;
    }
    fat_root->parent = fat_root;

    vfs_mkdir_p(mount_path, 0755);
    vfs_node_t *mp = NULL;
    if (vfs_resolve("/", mount_path, false, &mp) < 0 || !mp) {
        f_unmount(vol->drv_prefix);
        vol->used = false;
        vol->bdev = NULL;
        return -ENOENT;
    }

    mp->mounted_root = fat_root;
    fat_root->parent = mp->parent ? mp->parent : fat_root;

    char label[32] = { 0 };
    f_getlabel(vol->drv_prefix, label, NULL);
    klog(KLOG_INFO, "fatfs",
         "Mounted FAT/exFAT volume '%s' (/dev/%s -> %s, R/W LFN UTF-8)",
         label[0] ? label : "EFI-FAT", bdev->name, mount_path);
    return 0;
}
