/*
 * RotexOS - Ext2 / Ext3 / Ext4 VFS Driver Powered by `lwext4`!
 *
 * Uses Grzegorz Kostka's battle-tested `lwext4` library (`kernel/lwext4/`)
 * for full read/write Ext2/Ext3/Ext4 filesystem support:
 *   - 64-bit Block Group Descriptors (`INCOMPAT_64BIT`), Metadata Checksums (`CRC32C`),
 *     Extent Trees, HTree Indexed Directories, Symlinks, Xattrs, and Journaling!
 *   - Full POSIX/Linux VFS operations: `read`, `write`, `readdir`, `lookup`,
 *     `create`, `mkdir`, `symlink`, `readlink`, `unlink`, and `truncate`.
 */

#include <fs/vfs.h>
#include <subsys/subsys.h>
#include <mm/heap.h>
#include <rotex/string.h>
#include <rotex/klog.h>
#undef LIST_HEAD
#include <ext4.h>
#include <ext4_inode.h>

/* Global errno backing for freestanding `libc_shim/errno.h` */
int __rotex_kerrno = 0;

#define MAX_LWEXT4_MOUNTS   4

struct lwext4_mount_ctx {
    bool                       used;
    block_device_t            *bdev;
    char                       dev_name[32];
    char                       mp_prefix[32]; /* e.g., "/arch0/" */
    struct ext4_blockdev_iface bdif;
    struct ext4_blockdev       ext_bd;
    uint8_t                    ph_bbuf[4096];
    kmutex_t                   mtx;
};

struct lwext4_vnode_priv {
    struct lwext4_mount_ctx *ctx;
    char                     full_path[VFS_PATH_MAX]; /* e.g., "/arch0/usr/bin/bash" */
};

static struct lwext4_mount_ctx g_lwext4_mounts[MAX_LWEXT4_MOUNTS];
static uint32_t g_lwext4_mount_seq = 0;
static struct vfs_ops g_lwext4_ops;

/* ==========================================================================
 * `lwext4` Block Device Interface (`ext4_blockdev_iface`) -> RotexOS Storage
 * ========================================================================== */

static int lwext4_bd_open(struct ext4_blockdev *bdev) {
    (void)bdev;
    return EOK;
}

static int lwext4_bd_bread(struct ext4_blockdev *bdev, void *buf,
                           uint64_t blk_id, uint32_t blk_cnt) {
    if (!bdev || !bdev->bdif || !bdev->bdif->p_user) return EIO;
    block_device_t *disk = (block_device_t *)bdev->bdif->p_user;
    if (blk_cnt == 0) return EOK;

    int rc = storage_rw_sectors(disk, false, blk_id, blk_cnt, buf);
    return (rc == 0) ? EOK : EIO;
}

static int lwext4_bd_bwrite(struct ext4_blockdev *bdev, const void *buf,
                            uint64_t blk_id, uint32_t blk_cnt) {
    if (!bdev || !bdev->bdif || !bdev->bdif->p_user) return EIO;
    block_device_t *disk = (block_device_t *)bdev->bdif->p_user;
    if (blk_cnt == 0) return EOK;

    int rc = storage_rw_sectors(disk, true, blk_id, blk_cnt, (void *)buf);
    return (rc == 0) ? EOK : EIO;
}

static int lwext4_bd_close(struct ext4_blockdev *bdev) {
    (void)bdev;
    return EOK;
}

/* ==========================================================================
 * VFS Node Construction & Path Helpers
 * ========================================================================== */

static void build_child_path(char *out, size_t out_sz, const char *dir_path, const char *name) {
    size_t dl = strlen(dir_path);
    if (dl > 0 && dir_path[dl - 1] == '/') {
        snprintf(out, out_sz, "%s%s", dir_path, name);
    } else {
        snprintf(out, out_sz, "%s/%s", dir_path, name);
    }
}

static vfs_node_t *lwext4_make_vnode(struct lwext4_mount_ctx *ctx,
                                     const char *full_path,
                                     const char *leaf_name) {
    uint32_t ino_num = 0;
    struct ext4_inode raw_ino;
    memset(&raw_ino, 0, sizeof(raw_ino));

    kmutex_lock(&ctx->mtx);
    int r = ext4_raw_inode_fill(full_path, &ino_num, &raw_ino);
    kmutex_unlock(&ctx->mtx);
    if (r != EOK) {
        return NULL;
    }

    vfs_node_t *vn = kzalloc(sizeof(*vn));
    struct lwext4_vnode_priv *priv = kzalloc(sizeof(*priv));
    if (!vn || !priv) {
        kfree(vn);
        kfree(priv);
        return NULL;
    }

    priv->ctx = ctx;
    strlcpy(priv->full_path, full_path, sizeof(priv->full_path));

    uint32_t mode = raw_ino.mode;
    uint64_t fsize = (uint64_t)raw_ino.size_lo | ((uint64_t)raw_ino.size_hi << 32);

    strlcpy(vn->name, leaf_name ? leaf_name : "", sizeof(vn->name));
    vn->ino        = ino_num ? ino_num : 2;
    vn->mode       = mode;
    vn->uid        = raw_ino.uid;
    vn->gid        = raw_ino.gid;
    vn->size       = fsize;
    vn->mtime      = raw_ino.modification_time;
    vn->ops        = &g_lwext4_ops;
    vn->fs_private = priv;
    vn->refcount   = 1;
    spinlock_init(&vn->lock);
    list_init(&vn->children);
    list_init(&vn->sibling);
    return vn;
}

/* ==========================================================================
 * VFS Operations Backed by `lwext4`
 * ========================================================================== */

static ssize_t lwext4_vop_read(vfs_node_t *node, void *buf, size_t len,
                               uint64_t offset, uint32_t flags) {
    (void)flags;
    struct lwext4_vnode_priv *priv = node ? node->fs_private : NULL;
    if (!priv || !priv->ctx) return -EIO;
    if (S_ISDIR(node->mode)) return -EISDIR;
    if (len == 0) return 0;

    ext4_file f;
    memset(&f, 0, sizeof(f));

    kmutex_lock(&priv->ctx->mtx);
    int r = ext4_fopen2(&f, priv->full_path, O_RDONLY);
    if (r != EOK) {
        kmutex_unlock(&priv->ctx->mtx);
        return -r;
    }

    if (offset >= f.fsize) {
        ext4_fclose(&f);
        kmutex_unlock(&priv->ctx->mtx);
        return 0;
    }

    r = ext4_fseek(&f, (int64_t)offset, SEEK_SET);
    if (r != EOK) {
        ext4_fclose(&f);
        kmutex_unlock(&priv->ctx->mtx);
        return -r;
    }

    size_t rcnt = 0;
    r = ext4_fread(&f, buf, len, &rcnt);
    ext4_fclose(&f);
    kmutex_unlock(&priv->ctx->mtx);

    return (r == EOK) ? (ssize_t)rcnt : -r;
}

static ssize_t lwext4_vop_write(vfs_node_t *node, const void *buf, size_t len,
                                uint64_t offset, uint32_t flags) {
    (void)flags;
    struct lwext4_vnode_priv *priv = node ? node->fs_private : NULL;
    if (!priv || !priv->ctx) return -EIO;
    if (S_ISDIR(node->mode)) return -EISDIR;
    if (len == 0) return 0;

    ext4_file f;
    memset(&f, 0, sizeof(f));

    kmutex_lock(&priv->ctx->mtx);
    int r = ext4_fopen2(&f, priv->full_path, O_RDWR);
    if (r != EOK) {
        kmutex_unlock(&priv->ctx->mtx);
        return -r;
    }

    if (offset > f.fsize) {
        ext4_ftruncate(&f, offset);
    }
    ext4_fseek(&f, (int64_t)offset, SEEK_SET);

    size_t wcnt = 0;
    r = ext4_fwrite(&f, buf, len, &wcnt);
    if (r == EOK && f.fsize > node->size) {
        node->size = f.fsize;
    }
    ext4_fclose(&f);
    kmutex_unlock(&priv->ctx->mtx);

    return (r == EOK) ? (ssize_t)wcnt : -r;
}

static int lwext4_vop_readdir(vfs_node_t *dir, size_t index, struct vfs_dirent *out) {
    struct lwext4_vnode_priv *priv = dir ? dir->fs_private : NULL;
    if (!priv || !priv->ctx || !S_ISDIR(dir->mode)) return -ENOTDIR;

    ext4_dir d;
    memset(&d, 0, sizeof(d));

    kmutex_lock(&priv->ctx->mtx);
    int r = ext4_dir_open(&d, priv->full_path);
    if (r != EOK) {
        kmutex_unlock(&priv->ctx->mtx);
        return -r;
    }

    size_t cur = 0;
    int rc = -ENOENT;
    const ext4_direntry *de;
    while ((de = ext4_dir_entry_next(&d)) != NULL) {
        if (de->inode == 0 || de->name_length == 0) continue;
        if ((de->name_length == 1 && de->name[0] == '.') ||
            (de->name_length == 2 && de->name[0] == '.' && de->name[1] == '.')) {
            continue;
        }
        if (cur == index) {
            out->ino  = de->inode;
            out->type = de->inode_type;
            size_t nl = MIN((size_t)de->name_length, (size_t)VFS_NAME_MAX);
            memcpy(out->name, de->name, nl);
            out->name[nl] = '\0';
            rc = 0;
            break;
        }
        cur++;
    }

    ext4_dir_close(&d);
    kmutex_unlock(&priv->ctx->mtx);
    return rc;
}

static vfs_node_t *lwext4_vop_lookup(vfs_node_t *dir, const char *name) {
    struct lwext4_vnode_priv *priv = dir ? dir->fs_private : NULL;
    if (!priv || !priv->ctx || !S_ISDIR(dir->mode) || !name) return NULL;

    /* Check cached child vnodes first */
    uint64_t irq = spin_lock_irqsave(&dir->lock);
    vfs_node_t *child;
    list_for_each_entry(child, &dir->children, sibling) {
        if (strcmp(child->name, name) == 0) {
            spin_unlock_irqrestore(&dir->lock, irq);
            return child;
        }
    }
    spin_unlock_irqrestore(&dir->lock, irq);

    char child_path[VFS_PATH_MAX];
    build_child_path(child_path, sizeof(child_path), priv->full_path, name);

    vfs_node_t *vn = lwext4_make_vnode(priv->ctx, child_path, name);
    if (!vn) return NULL;

    vn->parent = dir;
    irq = spin_lock_irqsave(&dir->lock);
    list_add_tail(&vn->sibling, &dir->children);
    spin_unlock_irqrestore(&dir->lock, irq);
    return vn;
}

static int lwext4_vop_create(vfs_node_t *dir, const char *name, mode_t mode, vfs_node_t **out) {
    struct lwext4_vnode_priv *priv = dir ? dir->fs_private : NULL;
    if (!priv || !priv->ctx || !S_ISDIR(dir->mode) || !name) return -ENOTDIR;

    char child_path[VFS_PATH_MAX];
    build_child_path(child_path, sizeof(child_path), priv->full_path, name);

    ext4_file f;
    memset(&f, 0, sizeof(f));

    kmutex_lock(&priv->ctx->mtx);
    int r = ext4_fopen2(&f, child_path, O_RDWR | O_CREAT | O_TRUNC);
    if (r == EOK) {
        ext4_fclose(&f);
        ext4_mode_set(child_path, (mode & 07777U) | S_IFREG);
    }
    kmutex_unlock(&priv->ctx->mtx);
    if (r != EOK) return -r;

    vfs_node_t *vn = lwext4_make_vnode(priv->ctx, child_path, name);
    if (!vn) return -EIO;
    vn->parent = dir;
    uint64_t irq = spin_lock_irqsave(&dir->lock);
    list_add_tail(&vn->sibling, &dir->children);
    spin_unlock_irqrestore(&dir->lock, irq);
    if (out) *out = vn;
    return 0;
}

static int lwext4_vop_mkdir(vfs_node_t *dir, const char *name, mode_t mode, vfs_node_t **out) {
    struct lwext4_vnode_priv *priv = dir ? dir->fs_private : NULL;
    if (!priv || !priv->ctx || !S_ISDIR(dir->mode) || !name) return -ENOTDIR;

    char child_path[VFS_PATH_MAX];
    build_child_path(child_path, sizeof(child_path), priv->full_path, name);

    kmutex_lock(&priv->ctx->mtx);
    int r = ext4_dir_mk(child_path);
    if (r == EOK) {
        ext4_mode_set(child_path, (mode & 07777U) | S_IFDIR);
    }
    kmutex_unlock(&priv->ctx->mtx);
    if (r != EOK) return -r;

    vfs_node_t *vn = lwext4_make_vnode(priv->ctx, child_path, name);
    if (!vn) return -EIO;
    vn->parent = dir;
    uint64_t irq = spin_lock_irqsave(&dir->lock);
    list_add_tail(&vn->sibling, &dir->children);
    spin_unlock_irqrestore(&dir->lock, irq);
    if (out) *out = vn;
    return 0;
}

static int lwext4_vop_symlink(vfs_node_t *dir, const char *name, const char *target) {
    struct lwext4_vnode_priv *priv = dir ? dir->fs_private : NULL;
    if (!priv || !priv->ctx || !S_ISDIR(dir->mode) || !name || !target) return -EINVAL;

    char child_path[VFS_PATH_MAX];
    build_child_path(child_path, sizeof(child_path), priv->full_path, name);

    kmutex_lock(&priv->ctx->mtx);
    int r = ext4_fsymlink(target, child_path);
    kmutex_unlock(&priv->ctx->mtx);
    return (r == EOK) ? 0 : -r;
}

static ssize_t lwext4_vop_readlink(vfs_node_t *node, char *buf, size_t bufsz) {
    struct lwext4_vnode_priv *priv = node ? node->fs_private : NULL;
    if (!priv || !priv->ctx || !S_ISLNK(node->mode)) return -EINVAL;

    size_t rcnt = 0;
    kmutex_lock(&priv->ctx->mtx);
    int r = ext4_readlink(priv->full_path, buf, bufsz, &rcnt);
    kmutex_unlock(&priv->ctx->mtx);
    return (r == EOK) ? (ssize_t)rcnt : -r;
}

static int lwext4_vop_unlink(vfs_node_t *dir, const char *name) {
    struct lwext4_vnode_priv *priv = dir ? dir->fs_private : NULL;
    if (!priv || !priv->ctx || !S_ISDIR(dir->mode) || !name) return -ENOTDIR;

    char child_path[VFS_PATH_MAX];
    build_child_path(child_path, sizeof(child_path), priv->full_path, name);

    kmutex_lock(&priv->ctx->mtx);
    int r = ext4_fremove(child_path);
    if (r == EISDIR) {
        r = ext4_dir_rm(child_path);
    }
    kmutex_unlock(&priv->ctx->mtx);

    if (r == EOK) {
        uint64_t irq = spin_lock_irqsave(&dir->lock);
        vfs_node_t *child, *tmp;
        list_for_each_entry_safe(child, tmp, &dir->children, sibling) {
            if (strcmp(child->name, name) == 0) {
                list_del(&child->sibling);
                break;
            }
        }
        spin_unlock_irqrestore(&dir->lock, irq);
    }
    return (r == EOK) ? 0 : -r;
}

static int lwext4_vop_truncate(vfs_node_t *node, uint64_t new_size) {
    struct lwext4_vnode_priv *priv = node ? node->fs_private : NULL;
    if (!priv || !priv->ctx) return -EIO;

    ext4_file f;
    memset(&f, 0, sizeof(f));

    kmutex_lock(&priv->ctx->mtx);
    int r = ext4_fopen2(&f, priv->full_path, O_RDWR);
    if (r == EOK) {
        r = ext4_ftruncate(&f, new_size);
        if (r == EOK) node->size = new_size;
        ext4_fclose(&f);
    }
    kmutex_unlock(&priv->ctx->mtx);
    return (r == EOK) ? 0 : -r;
}

static short lwext4_vop_poll(vfs_node_t *n, short ev) {
    (void)n;
    return ev & (POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM);
}

static struct vfs_ops g_lwext4_ops = {
    .read     = lwext4_vop_read,
    .write    = lwext4_vop_write,
    .readdir  = lwext4_vop_readdir,
    .lookup   = lwext4_vop_lookup,
    .create   = lwext4_vop_create,
    .mkdir    = lwext4_vop_mkdir,
    .symlink  = lwext4_vop_symlink,
    .readlink = lwext4_vop_readlink,
    .unlink   = lwext4_vop_unlink,
    .truncate = lwext4_vop_truncate,
    .poll     = lwext4_vop_poll,
};

/* ==========================================================================
 * `ext4_try_mount` Entry Point
 * ========================================================================== */

int ext4_try_mount(block_device_t *bdev, const char *mount_path) {
    if (!bdev || !mount_path || bdev->total_sectors < 8) return -EINVAL;

    /* Fast superblock magic pre-check at byte offset 1024 (`0xEF53`) so non-ext4
     * partitions (GPT ESP FAT32, swap, raw disks) fail immediately without noise */
    uint8_t sb_probe[2048];
    uint32_t probe_secs = (2048U + bdev->sector_size - 1U) / bdev->sector_size;
    if (probe_secs * bdev->sector_size > sizeof(sb_probe)) return -EINVAL;
    if (storage_rw_sectors(bdev, false, 0, probe_secs, sb_probe) < 0) {
        return -EIO;
    }
    uint16_t sb_magic = *(const uint16_t *)(sb_probe + 1024 + 0x38);
    if (sb_magic != 0xEF53U) {
        return -EINVAL;
    }

    int slot = -1;
    for (int i = 0; i < MAX_LWEXT4_MOUNTS; i++) {
        if (!g_lwext4_mounts[i].used) { slot = i; break; }
    }
    if (slot < 0) return -ENOSPC;

    struct lwext4_mount_ctx *ctx = &g_lwext4_mounts[slot];
    memset(ctx, 0, sizeof(*ctx));
    ctx->bdev = bdev;
    kmutex_init(&ctx->mtx);

    uint32_t seq = __atomic_fetch_add(&g_lwext4_mount_seq, 1, __ATOMIC_RELAXED);
    snprintf(ctx->dev_name, sizeof(ctx->dev_name), "ext4dev%u", seq);
    snprintf(ctx->mp_prefix, sizeof(ctx->mp_prefix), "/lwext%u/", seq);

    ctx->bdif.open    = lwext4_bd_open;
    ctx->bdif.bread   = lwext4_bd_bread;
    ctx->bdif.bwrite  = lwext4_bd_bwrite;
    ctx->bdif.close   = lwext4_bd_close;
    ctx->bdif.ph_bsize = bdev->sector_size;
    ctx->bdif.ph_bcnt  = bdev->total_sectors;
    ctx->bdif.ph_bbuf  = ctx->ph_bbuf;
    ctx->bdif.p_user   = bdev;

    ctx->ext_bd.bdif      = &ctx->bdif;
    ctx->ext_bd.part_offset = 0;
    ctx->ext_bd.part_size   = bdev->total_sectors * (uint64_t)bdev->sector_size;

    int r = ext4_device_register(&ctx->ext_bd, ctx->dev_name);
    if (r != EOK) {
        return -r;
    }

    /* Try mounting R/W first; fallback to read-only if journal/incompat requires RO */
    bool ro_fallback = false;
    r = ext4_mount(ctx->dev_name, ctx->mp_prefix, false);
    if (r != EOK) {
        ro_fallback = true;
        r = ext4_mount(ctx->dev_name, ctx->mp_prefix, true);
        if (r != EOK) {
            ext4_device_unregister(ctx->dev_name);
            return -r;
        }
    } else {
        ext4_recover(ctx->mp_prefix);
    }

    ctx->used = true;
    vfs_node_t *ext_root = lwext4_make_vnode(ctx, ctx->mp_prefix, "");
    if (!ext_root) {
        ext4_umount(ctx->mp_prefix);
        ext4_device_unregister(ctx->dev_name);
        ctx->used = false;
        return -EIO;
    }
    ext_root->parent = ext_root;

    vfs_mkdir_p(mount_path, 0755);
    vfs_node_t *mp = NULL;
    if (vfs_resolve("/", mount_path, false, &mp) < 0 || !mp) {
        ctx->used = false;
        return -ENOENT;
    }

    mp->mounted_root = ext_root;
    ext_root->parent = mp->parent ? mp->parent : ext_root;

    struct ext4_mount_stats st;
    memset(&st, 0, sizeof(st));
    ext4_mount_point_stats(ctx->mp_prefix, &st);

    klog(KLOG_INFO, "lwext4",
         "Mounted Ext2/3/4 volume '%s' (/dev/%s -> %s, %s, blk=%uB, free=%llu MiB)",
         st.volume_name[0] ? st.volume_name : "ArchRoot",
         bdev->name, mount_path, ro_fallback ? "ro" : "rw",
         st.block_size,
         (unsigned long long)((st.free_blocks_count * st.block_size) / (1024ULL * 1024ULL)));
    return 0;
}
