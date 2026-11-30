/*
 * RotexOS - Generated `lwext4` Configuration
 *
 * Full Ext2 / Ext3 / Ext4 read/write support with extents, HTree directory
 * indexing, metadata CRC32C checksums, journaling, and kernel heap integration.
 */

#ifndef ROTEX_GENERATED_EXT4_CONFIG_H
#define ROTEX_GENERATED_EXT4_CONFIG_H

#define CONFIG_EXT_FEATURE_SET_LVL      4
#define CONFIG_JOURNALING_ENABLE        1
#define CONFIG_XATTR_ENABLE             1
#define CONFIG_EXTENTS_ENABLE           1
#define CONFIG_HAVE_OWN_ERRNO           0
#define CONFIG_DEBUG_PRINTF             0
#define CONFIG_DEBUG_ASSERT             0
#define CONFIG_BLOCK_DEV_CACHE_SIZE     32
#define CONFIG_EXT4_MAX_BLOCKDEV_NAME   32
#define CONFIG_EXT4_BLOCKDEVS_COUNT     8
#define CONFIG_EXT4_MOUNTPOINTS_COUNT   8
#define CONFIG_HAVE_OWN_OFLAGS          1
#define CONFIG_MAX_TRUNCATE_SIZE        (16ULL * 1024ULL * 1024ULL)
#define CONFIG_UNALIGNED_ACCESS         1
#define CONFIG_USE_USER_MALLOC          0

#endif /* ROTEX_GENERATED_EXT4_CONFIG_H */
