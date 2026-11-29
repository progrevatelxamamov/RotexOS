/*
 * RotexOS - Ext2 / Ext4 Block Filesystem Driver
 *
 * Designed specifically for the user's goal:
 *   "я просто возьму диск arch linux и запущу ядро с ним"
 *   ("I will simply take an Arch Linux disk and boot the kernel with it")
 *
 * Supports:
 *   - Superblock validation (`s_magic == 0xEF53`), 1K / 2K / 4K block sizes
 *   - 32-byte (Ext2/3) and 64-byte (`INCOMPAT_64BIT` modern Arch `mkfs.ext4`)
 *     Block Group Descriptors!
 *   - Variable inode sizes (`s_inode_size` = 128, 256, etc.)
 *   - Both modern Ext4 Extent Trees (`EXT4_EXTENTS_FL = 0x80000`, depth 0..4)
 *     AND classic Ext2/3 direct + indirect block pointers!
 *   - Fast inline symlinks (<= 60 bytes in `i_block[]`) and extent-backed symlinks
 *   - Linear directory entry scanning (`readdir` & `lookup`)
 */

#include <fs/vfs.h>
#include <subsys/subsys.h>
#include <mm/heap.h>
#include <rotex/string.h>
#include <rotex/klog.h>

#define EXT4_SUPER_MAGIC        0xEF53
#define EXT4_ROOT_INO           2
#define EXT4_EXTENTS_FL         0x00080000U
#define EXT4_EXT_MAGIC          0xF30AU
#define EXT4_FEATURE_INCOMPAT_64BIT 0x0080U

struct PACKED ext4_superblock {
    uint32_t s_inodes_count;
    uint32_t s_blocks_count_lo;
    uint32_t s_r_blocks_count_lo;
    uint32_t s_free_blocks_count_lo;
    uint32_t s_free_inodes_count;
    uint32_t s_first_data_block;
    uint32_t s_log_block_size;
    uint32_t s_log_cluster_size;
    uint32_t s_blocks_per_group;
    uint32_t s_clusters_per_group;
    uint32_t s_inodes_per_group;
    uint32_t s_mtime;
    uint32_t s_wtime;
    uint16_t s_mnt_count;
    uint16_t s_max_mnt_count;
    uint16_t s_magic;
    uint16_t s_state;
    uint16_t s_errors;
    uint16_t s_minor_rev_level;
    uint32_t s_lastcheck;
    uint32_t s_checkinterval;
    uint32_t s_creator_os;
    uint32_t s_rev_level;
    uint16_t s_def_resuid;
    uint16_t s_def_resgid;
    /* EXT4_DYNAMIC_REV */
    uint32_t s_first_ino;
    uint16_t s_inode_size;
    uint16_t s_block_group_nr;
    uint32_t s_feature_compat;
    uint32_t s_feature_incompat;
    uint32_t s_feature_ro_compat;
    uint8_t  s_uuid[16];
    char     s_volume_name[16];
    char     s_last_mounted[64];
    uint32_t s_algorithm_usage_bitmap;
    uint8_t  s_prealloc_blocks;
    uint8_t  s_prealloc_dir_blocks;
    uint16_t s_reserved_gdt_blocks;
    uint8_t  s_journal_uuid[16];
    uint32_t s_journal_inum;
    uint32_t s_journal_dev;
    uint32_t s_last_orphan;
    uint32_t s_hash_seed[4];
    uint8_t  s_def_hash_version;
    uint8_t  s_jnl_backup_type;
    uint16_t s_desc_size;
};

struct PACKED ext4_group_desc {
    uint32_t bg_block_bitmap_lo;
    uint32_t bg_inode_bitmap_lo;
    uint32_t bg_inode_table_lo;
    uint16_t bg_free_blocks_count_lo;
    uint16_t bg_free_inodes_count_lo;
    uint16_t bg_used_dirs_count_lo;
    uint16_t bg_flags;
    uint32_t bg_exclude_bitmap_lo;
    uint16_t bg_block_bitmap_csum_lo;
    uint16_t bg_inode_bitmap_csum_lo;
    uint16_t bg_itable_unused_lo;
    uint16_t bg_checksum;
    /* 64-bit extension fields */
    uint32_t bg_block_bitmap_hi;
    uint32_t bg_inode_bitmap_hi;
    uint32_t bg_inode_table_hi;
};

struct PACKED ext4_inode {
    uint16_t i_mode;
    uint16_t i_uid;
    uint32_t i_size_lo;
    uint32_t i_atime;
    uint32_t i_ctime;
    uint32_t i_mtime;
    uint32_t i_dtime;
    uint16_t i_gid;
    uint16_t i_links_count;
    uint32_t i_blocks_lo;
    uint32_t i_flags;
    uint32_t i_osd1;
    uint32_t i_block[15];
    uint32_t i_generation;
    uint32_t i_file_acl_lo;
    uint32_t i_size_high;
};

struct PACKED ext4_extent_header {
    uint16_t eh_magic;      /* 0xF30A */
    uint16_t eh_entries;
    uint16_t eh_max;
    uint16_t eh_depth;
    uint32_t eh_generation;
};

struct PACKED ext4_extent {
    uint32_t ee_block;
    uint16_t ee_len;
    uint16_t ee_start_hi;
    uint32_t ee_start_lo;
};

struct PACKED ext4_extent_idx {
    uint32_t ei_block;
    uint32_t ei_leaf_lo;
    uint16_t ei_leaf_hi;
    uint16_t ei_unused;
};

struct PACKED ext4_dir_entry_2 {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t  name_len;
    uint8_t  file_type;
    char     name[];
};

struct ext4_fs {
    block_device_t *bdev;
    uint32_t        block_size;
    uint32_t        inodes_per_group;
    uint32_t        inode_size;
    uint32_t        desc_size;
    uint32_t        first_data_block;
    bool            is_64bit;
};

struct ext4_node_priv {
    struct ext4_fs   *fs;
    uint32_t          ino_num;
    struct ext4_inode raw_inode;
};

static struct vfs_ops g_ext4_ops;

static int ext4_read_bytes(struct ext4_fs *fs, uint64_t byte_off, void *dst, size_t len) {
    uint32_t sec_sz = fs->bdev->sector_size ? fs->bdev->sector_size : 512;
    uint64_t start_lba = byte_off / sec_sz;
    uint64_t end_lba   = (byte_off + len + sec_sz - 1) / sec_sz;
    uint32_t lba_cnt   = (uint32_t)(end_lba - start_lba);

    uint8_t *tmp = kmalloc((size_t)lba_cnt * sec_sz);
    if (!tmp) return -ENOMEM;

    int rc = storage_rw_sectors(fs->bdev, false, start_lba, lba_cnt, tmp);
    if (rc == 0) {
        memcpy(dst, tmp + (byte_off % sec_sz), len);
    }
    kfree(tmp);
    return rc;
}

static int ext4_read_fs_block(struct ext4_fs *fs, uint64_t fs_block, void *dst) {
    return ext4_read_bytes(fs, fs_block * fs->block_size, dst, fs->block_size);
}

static int ext4_load_inode(struct ext4_fs *fs, uint32_t ino, struct ext4_inode *out) {
    if (ino == 0) return -ENOENT;
    uint32_t bg_idx   = (ino - 1) / fs->inodes_per_group;
    uint32_t local_ix = (ino - 1) % fs->inodes_per_group;

    uint64_t gdt_block = (fs->block_size == 1024) ? 2 : 1;
    uint64_t gd_off    = gdt_block * fs->block_size + (uint64_t)bg_idx * fs->desc_size;

    struct ext4_group_desc gd;
    memset(&gd, 0, sizeof(gd));
    size_t to_read = MIN(sizeof(gd), (size_t)fs->desc_size);
    int rc = ext4_read_bytes(fs, gd_off, &gd, to_read);
    if (rc < 0) return rc;

    uint64_t itable_blk = gd.bg_inode_table_lo;
    if (fs->is_64bit && fs->desc_size >= 64) {
        itable_blk |= ((uint64_t)gd.bg_inode_table_hi << 32);
    }

    uint64_t inode_byte_off = itable_blk * fs->block_size + (uint64_t)local_ix * fs->inode_size;
    return ext4_read_bytes(fs, inode_byte_off, out, sizeof(struct ext4_inode));
}

/* Map logical file block -> physical FS block via Ext4 Extent Tree or Ext2 Indirects */
static uint64_t ext4_map_logical_block(struct ext4_fs *fs, const struct ext4_inode *inode,
                                       uint32_t lblock) {
    if (inode->i_flags & EXT4_EXTENTS_FL) {
        uint8_t *node_buf = NULL;
        const struct ext4_extent_header *eh = (const struct ext4_extent_header *)inode->i_block;

        for (int depth_guard = 0; depth_guard < 6; depth_guard++) {
            if (eh->eh_magic != EXT4_EXT_MAGIC) {
                if (node_buf) kfree(node_buf);
                return 0;
            }
            if (eh->eh_depth == 0) {
                const struct ext4_extent *ext = (const struct ext4_extent *)(eh + 1);
                for (uint16_t i = 0; i < eh->eh_entries; i++) {
                    uint16_t len = ext[i].ee_len;
                    bool uninit = (len > 32768);
                    if (uninit) len -= 32768;
                    if (lblock >= ext[i].ee_block && lblock < ext[i].ee_block + len) {
                        if (uninit) {
                            if (node_buf) kfree(node_buf);
                            return 0;
                        }
                        uint64_t start = ((uint64_t)ext[i].ee_start_hi << 32) | ext[i].ee_start_lo;
                        if (node_buf) kfree(node_buf);
                        return start + (lblock - ext[i].ee_block);
                    }
                }
                if (node_buf) kfree(node_buf);
                return 0;
            } else {
                const struct ext4_extent_idx *idx = (const struct ext4_extent_idx *)(eh + 1);
                if (eh->eh_entries == 0) {
                    if (node_buf) kfree(node_buf);
                    return 0;
                }
                uint16_t chosen = 0;
                for (uint16_t i = 0; i < eh->eh_entries; i++) {
                    if (lblock >= idx[i].ei_block) chosen = i;
                    else break;
                }
                uint64_t child_blk = ((uint64_t)idx[chosen].ei_leaf_hi << 32) | idx[chosen].ei_leaf_lo;
                if (!node_buf) {
                    node_buf = kmalloc(fs->block_size);
                    if (!node_buf) return 0;
                }
                if (ext4_read_fs_block(fs, child_blk, node_buf) < 0) {
                    kfree(node_buf);
                    return 0;
                }
                eh = (const struct ext4_extent_header *)node_buf;
            }
        }
        if (node_buf) kfree(node_buf);
        return 0;
    }

    /* Classic Ext2/Ext3 direct + single/double indirect blocks */
    uint32_t ptrs_per_blk = fs->block_size / 4;
    if (lblock < 12) {
        return inode->i_block[lblock];
    }
    lblock -= 12;
    if (lblock < ptrs_per_blk) {
        if (inode->i_block[12] == 0) return 0;
        uint32_t *ind = kmalloc(fs->block_size);
        if (!ind) return 0;
        uint64_t res = 0;
        if (ext4_read_fs_block(fs, inode->i_block[12], ind) == 0) {
            res = ind[lblock];
        }
        kfree(ind);
        return res;
    }
    lblock -= ptrs_per_blk;
    if (lblock < ptrs_per_blk * ptrs_per_blk && inode->i_block[13] != 0) {
        uint32_t *ind = kmalloc(fs->block_size);
        if (!ind) return 0;
        uint64_t res = 0;
        if (ext4_read_fs_block(fs, inode->i_block[13], ind) == 0) {
            uint32_t l1 = ind[lblock / ptrs_per_blk];
            if (l1 != 0 && ext4_read_fs_block(fs, l1, ind) == 0) {
                res = ind[lblock % ptrs_per_blk];
            }
        }
        kfree(ind);
        return res;
    }
    return 0;
}

static vfs_node_t *ext4_build_vnode(struct ext4_fs *fs, uint32_t ino_num, const char *name) {
    struct ext4_inode raw;
    if (ext4_load_inode(fs, ino_num, &raw) < 0) return NULL;

    vfs_node_t *vn = kzalloc(sizeof(vfs_node_t));
    struct ext4_node_priv *priv = kzalloc(sizeof(*priv));
    if (!vn || !priv) {
        kfree(vn);
        kfree(priv);
        return NULL;
    }

    priv->fs = fs;
    priv->ino_num = ino_num;
    priv->raw_inode = raw;

    strlcpy(vn->name, name ? name : "", sizeof(vn->name));
    vn->ino      = ino_num;
    vn->mode     = raw.i_mode;
    vn->uid      = raw.i_uid;
    vn->gid      = raw.i_gid;
    vn->size     = S_ISDIR(raw.i_mode)
                 ? raw.i_size_lo
                 : (((uint64_t)raw.i_size_high << 32) | raw.i_size_lo);
    vn->mtime    = raw.i_mtime;
    vn->ops      = &g_ext4_ops;
    vn->fs_private = priv;
    spinlock_init(&vn->lock);
    list_init(&vn->children);
    list_init(&vn->sibling);
    vn->refcount = 1;
    return vn;
}

static ssize_t ext4_vop_read(vfs_node_t *node, void *buf, size_t len, uint64_t offset, uint32_t flags) {
    (void)flags;
    struct ext4_node_priv *priv = node->fs_private;
    if (!priv || offset >= node->size) return 0;

    struct ext4_fs *fs = priv->fs;
    size_t to_read = (size_t)MIN((uint64_t)len, node->size - offset);
    uint8_t *dst = buf;
    size_t done = 0;

    uint8_t *blk_buf = kmalloc(fs->block_size);
    if (!blk_buf) return -ENOMEM;

    while (done < to_read) {
        uint64_t pos = offset + done;
        uint32_t lblk = (uint32_t)(pos / fs->block_size);
        size_t boff = (size_t)(pos % fs->block_size);
        size_t chunk = MIN(to_read - done, fs->block_size - boff);

        uint64_t pblk = ext4_map_logical_block(fs, &priv->raw_inode, lblk);
        if (pblk == 0) {
            /* Sparse hole */
            memset(dst + done, 0, chunk);
        } else {
            if (ext4_read_fs_block(fs, pblk, blk_buf) < 0) {
                kfree(blk_buf);
                return done > 0 ? (ssize_t)done : -EIO;
            }
            memcpy(dst + done, blk_buf + boff, chunk);
        }
        done += chunk;
    }

    kfree(blk_buf);
    return (ssize_t)done;
}

static ssize_t ext4_vop_readlink(vfs_node_t *node, char *buf, size_t bufsz) {
    if (!S_ISLNK(node->mode)) return -EINVAL;
    struct ext4_node_priv *priv = node->fs_private;
    size_t len = (size_t)MIN(node->size, (uint64_t)bufsz);
    /* Fast symlink stored inline inside `i_block[0..14]` (<= 60 bytes) */
    if (node->size <= 60 && !(priv->raw_inode.i_flags & EXT4_EXTENTS_FL)) {
        memcpy(buf, priv->raw_inode.i_block, len);
        return (ssize_t)len;
    }
    return ext4_vop_read(node, buf, len, 0, 0);
}

static vfs_node_t *ext4_vop_lookup(vfs_node_t *dir, const char *name) {
    if (!S_ISDIR(dir->mode)) return NULL;

    /* Check cached child list first */
    uint64_t irq = spin_lock_irqsave(&dir->lock);
    vfs_node_t *cached;
    list_for_each_entry(cached, &dir->children, sibling) {
        if (strcmp(cached->name, name) == 0) {
            spin_unlock_irqrestore(&dir->lock, irq);
            return cached->mounted_root ? cached->mounted_root : cached;
        }
    }
    spin_unlock_irqrestore(&dir->lock, irq);

    struct ext4_node_priv *priv = dir->fs_private;
    struct ext4_fs *fs = priv->fs;
    uint8_t *dir_buf = kmalloc((size_t)dir->size);
    if (!dir_buf) return NULL;

    if (ext4_vop_read(dir, dir_buf, (size_t)dir->size, 0, 0) <= 0) {
        kfree(dir_buf);
        return NULL;
    }

    size_t off = 0;
    size_t target_len = strlen(name);
    vfs_node_t *found = NULL;

    while (off + sizeof(struct ext4_dir_entry_2) <= dir->size) {
        struct ext4_dir_entry_2 *de = (struct ext4_dir_entry_2 *)(dir_buf + off);
        if (de->rec_len == 0) break;
        if (de->inode != 0 && de->name_len == target_len &&
            memcmp(de->name, name, target_len) == 0) {
            found = ext4_build_vnode(fs, de->inode, name);
            if (found) {
                found->parent = dir;
                irq = spin_lock_irqsave(&dir->lock);
                list_add_tail(&found->sibling, &dir->children);
                spin_unlock_irqrestore(&dir->lock, irq);
            }
            break;
        }
        off += de->rec_len;
    }

    kfree(dir_buf);
    return found;
}

static int ext4_vop_readdir(vfs_node_t *dir, size_t index, struct vfs_dirent *out) {
    if (!S_ISDIR(dir->mode)) return -ENOTDIR;
    uint8_t *dir_buf = kmalloc((size_t)dir->size);
    if (!dir_buf) return -ENOMEM;

    if (ext4_vop_read(dir, dir_buf, (size_t)dir->size, 0, 0) <= 0) {
        kfree(dir_buf);
        return -EIO;
    }

    size_t off = 0;
    size_t cur_idx = 0;
    int rc = -ENOENT;

    while (off + sizeof(struct ext4_dir_entry_2) <= dir->size) {
        struct ext4_dir_entry_2 *de = (struct ext4_dir_entry_2 *)(dir_buf + off);
        if (de->rec_len == 0) break;
        if (de->inode != 0 && de->name_len > 0) {
            if (cur_idx == index) {
                out->ino = de->inode;
                out->type = de->file_type ? de->file_type : 8;
                size_t nl = MIN((size_t)de->name_len, (size_t)VFS_NAME_MAX);
                memcpy(out->name, de->name, nl);
                out->name[nl] = '\0';
                rc = 0;
                break;
            }
            cur_idx++;
        }
        off += de->rec_len;
    }

    kfree(dir_buf);
    return rc;
}

static short ext4_vop_poll(vfs_node_t *n, short ev) {
    (void)n;
    return ev & (POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM);
}

static struct vfs_ops g_ext4_ops = {
    .read     = ext4_vop_read,
    .readdir  = ext4_vop_readdir,
    .lookup   = ext4_vop_lookup,
    .readlink = ext4_vop_readlink,
    .poll     = ext4_vop_poll,
};

int ext4_try_mount(block_device_t *bdev, const char *mount_path) {
    if (!bdev || !mount_path) return -EINVAL;

    struct ext4_fs *fs = kzalloc(sizeof(*fs));
    if (!fs) return -ENOMEM;
    fs->bdev = bdev;

    struct ext4_superblock sb;
    if (ext4_read_bytes(fs, 1024, &sb, sizeof(sb)) < 0 || sb.s_magic != EXT4_SUPER_MAGIC) {
        kfree(fs);
        return -EINVAL;
    }

    fs->block_size       = 1024U << sb.s_log_block_size;
    fs->inodes_per_group = sb.s_inodes_per_group;
    fs->inode_size       = (sb.s_rev_level >= 1 && sb.s_inode_size >= 128) ? sb.s_inode_size : 128;
    fs->is_64bit         = (sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) != 0;
    fs->desc_size        = (fs->is_64bit && sb.s_desc_size >= 64) ? sb.s_desc_size : 32;
    fs->first_data_block = sb.s_first_data_block;

    vfs_node_t *ext_root = ext4_build_vnode(fs, EXT4_ROOT_INO, "");
    if (!ext_root) {
        kfree(fs);
        return -EIO;
    }
    ext_root->parent = ext_root;

    vfs_mkdir_p(mount_path, 0755);
    vfs_node_t *mp = NULL;
    if (vfs_resolve("/", mount_path, false, &mp) < 0 || !mp) {
        kfree(fs);
        return -ENOENT;
    }

    mp->mounted_root = ext_root;
    ext_root->parent = mp->parent ? mp->parent : ext_root;

    klog(KLOG_INFO, "ext4",
         "Mounted Ext2/Ext4 volume '%s' (%s) at %s [block=%uB inode=%uB 64bit=%d]",
         sb.s_volume_name[0] ? sb.s_volume_name : "ArchRoot",
         bdev->name, mount_path, fs->block_size, fs->inode_size, fs->is_64bit);
    return 0;
}
