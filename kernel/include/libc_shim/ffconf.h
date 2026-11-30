/*
 * RotexOS - ELM-ChaN FatFs Configuration (`ffconf.h`)
 *
 * Enables FAT12 / FAT16 / FAT32 / exFAT with 255-char Long File Names (LFN),
 * 64-bit LBA, UTF-8 / CP437, and up to 4 mounted volumes (UEFI ESP + USB drives).
 */

#ifndef ROTEX_FFCONF_H
#define ROTEX_FFCONF_H

#define FFCONF_DEF          80386

#define FF_FS_READONLY      0
#define FF_FS_MINIMIZE      0
#define FF_USE_FIND         0
#define FF_USE_MKFS         0
#define FF_USE_FASTSEEK     0
#define FF_USE_EXPAND       0
#define FF_USE_CHMOD        0
#define FF_USE_LABEL        1
#define FF_USE_FORWARD      0
#define FF_USE_STRFUNC      0
#define FF_PRINT_LLI        0
#define FF_PRINT_FLOAT      0
#define FF_STRF_ENCODE      0

#define FF_CODE_PAGE        437
#define FF_USE_LFN          3       /* Dynamic heap LFN via ff_memalloc/ff_memfree */
#define FF_MAX_LFN          255
#define FF_LFN_UNICODE      2       /* UTF-8 API! */
#define FF_LFN_BUF          255
#define FF_SFN_BUF          12
#define FF_FS_RPATH         0
#define FF_PATH_DEPTH       10

#define FF_VOLUMES          4
#define FF_STR_VOLUME_ID    0
#define FF_VOLUME_STRS      "ESP","USB0","USB1","USB2"
#define FF_MULTI_PARTITION  0
#define FF_MIN_SS           512
#define FF_MAX_SS           512
#define FF_LBA64            1
#define FF_MIN_GPT          0x10000000
#define FF_USE_TRIM         0

#define FF_FS_TINY          0
#define FF_FS_EXFAT         1
#define FF_FS_NORTC         1
#define FF_NORTC_MON        11
#define FF_NORTC_MDAY       29
#define FF_NORTC_YEAR       2026
#define FF_FS_CRTIME        0
#define FF_FS_NOFSINFO      0
#define FF_FS_LOCK          0
#define FF_FS_REENTRANT     0
#define FF_FS_TIMEOUT       1000
#define FS_FATFS_WINDOW_ALIGNMENT 8

#endif /* ROTEX_FFCONF_H */
