/*
 * RotexOS - Virtual File System (VFS), Mount Table, Ramfs, Devfs, Procfs, Sysfs & Ext4
 *
 * Provides a full POSIX/Linux VFS layer capable of mounting:
 *   - `ramfs` / `tmpfs` (for `/run`, `/tmp`, `/dev/shm`, initramfs)
 *   - `devfs` (`/dev/null`, `/dev/zero`, `/dev/urandom`, `/dev/tty`, `/dev/pts/`,
 *              `/dev/dri/card0`, `/dev/fb0`, `/dev/input/eventN`, `/dev/snd/`,
 *              `/dev/sdaN`, `/dev/nvme0n1pN`)
 *   - `procfs` (`/proc/cpuinfo`, `/proc/meminfo`, `/proc/mounts`, `/proc/self/`, `/proc/version`)
 *   - `sysfs` (`/sys/class/drm`, `/sys/class/input`, `/sys/bus/pci`, `/sys/devices`)
 *   - `ext2/ext4` & `fat32` block filesystems so an Arch Linux root disk can be
 *     mounted directly as `/` and booted into systemd / KDE Plasma 6 Wayland!
 */

#ifndef ROTEX_FS_VFS_H
#define ROTEX_FS_VFS_H

#include <rotex/types.h>
#include <rotex/list.h>
#include <rotex/sync.h>

#define VFS_NAME_MAX        255
#define VFS_PATH_MAX        1024

/* Node types (aligned with POSIX S_IFMT) */
#define S_IFMT              0170000U
#define S_IFSOCK            0140000U
#define S_IFLNK             0120000U
#define S_IFREG             0100000U
#define S_IFBLK             0060000U
#define S_IFDIR             0040000U
#define S_IFCHR             0020000U
#define S_IFIFO             0010000U

#define S_ISREG(m)          (((m) & S_IFMT) == S_IFREG)
#define S_ISDIR(m)          (((m) & S_IFMT) == S_IFDIR)
#define S_ISCHR(m)          (((m) & S_IFMT) == S_IFCHR)
#define S_ISBLK(m)          (((m) & S_IFMT) == S_IFBLK)
#define S_ISLNK(m)          (((m) & S_IFMT) == S_IFLNK)
#define S_ISFIFO(m)         (((m) & S_IFMT) == S_IFIFO)
#define S_ISSOCK(m)         (((m) & S_IFMT) == S_IFSOCK)

/* Linux open(2) flags */
#define O_RDONLY            00000000
#define O_WRONLY            00000001
#define O_RDWR              00000002
#define O_ACCMODE           00000003
#define O_CREAT             00000100
#define O_EXCL              00000200
#define O_NOCTTY            00000400
#define O_TRUNC             00001000
#define O_APPEND            00002000
#define O_NONBLOCK          00004000
#define O_DIRECTORY         00200000
#define O_NOFOLLOW          00400000
#define O_CLOEXEC           02000000

#define AT_FDCWD            (-100)
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR        0x200
#define AT_EMPTY_PATH       0x1000

#define SEEK_SET            0
#define SEEK_CUR            1
#define SEEK_END            2

/* Poll event bitmasks (POSIX / Linux ABI) */
#define POLLIN              0x0001
#define POLLPRI             0x0002
#define POLLOUT             0x0004
#define POLLERR             0x0008
#define POLLHUP             0x0010
#define POLLNVAL            0x0020
#define POLLRDNORM          0x0040
#define POLLWRNORM          0x0100

/* Linux x86_64 `struct stat` exact binary layout (144 bytes) */
struct linux_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t __pad0;
    uint64_t st_rdev;
    int64_t  st_size;
    int64_t  st_blksize;
    int64_t  st_blocks;
    int64_t  st_atime_sec;
    int64_t  st_atime_nsec;
    int64_t  st_mtime_sec;
    int64_t  st_mtime_nsec;
    int64_t  st_ctime_sec;
    int64_t  st_ctime_nsec;
    int64_t  __unused[3];
};

struct vfs_dirent {
    ino_t    ino;
    uint8_t  type;
    char     name[VFS_NAME_MAX + 1];
};

struct vfs_node;
struct file_desc;
struct vm_area;

struct vfs_ops {
    ssize_t (*read)(struct vfs_node *node, void *buf, size_t len, uint64_t offset, uint32_t flags);
    ssize_t (*write)(struct vfs_node *node, const void *buf, size_t len, uint64_t offset, uint32_t flags);
    int     (*open)(struct vfs_node *node, uint32_t flags);
    int     (*close)(struct vfs_node *node);
    int     (*ioctl)(struct vfs_node *node, unsigned long req, unsigned long arg);
    short   (*poll)(struct vfs_node *node, short events);
    int     (*mmap)(struct vfs_node *node, struct vm_area *vma);
    int     (*readdir)(struct vfs_node *dir, size_t index, struct vfs_dirent *out);
    struct vfs_node *(*lookup)(struct vfs_node *dir, const char *name);
    int     (*create)(struct vfs_node *dir, const char *name, mode_t mode, struct vfs_node **out);
    int     (*mkdir)(struct vfs_node *dir, const char *name, mode_t mode, struct vfs_node **out);
    int     (*symlink)(struct vfs_node *dir, const char *name, const char *target);
    ssize_t (*readlink)(struct vfs_node *node, char *buf, size_t bufsz);
    int     (*unlink)(struct vfs_node *dir, const char *name);
    int     (*truncate)(struct vfs_node *node, uint64_t new_size);
};

typedef struct vfs_node {
    char                name[VFS_NAME_MAX + 1];
    ino_t               ino;
    mode_t              mode;
    uid_t               uid;
    gid_t               gid;
    dev_t               rdev;
    uint64_t            size;
    int64_t             mtime;
    const struct vfs_ops *ops;
    void               *fs_private;
    struct vfs_node    *parent;
    struct vfs_node    *mounted_root; /* Mountpoint redirection */
    spinlock_t          lock;
    struct list_head    children;
    struct list_head    sibling;
    volatile uint32_t   refcount;
} vfs_node_t;

typedef enum {
    FD_TYPE_VNODE    = 0,
    FD_TYPE_PIPE     = 1,
    FD_TYPE_SOCKET   = 2,
    FD_TYPE_EPOLL    = 3,
    FD_TYPE_EVENTFD  = 4,
    FD_TYPE_TIMERFD  = 5,
    FD_TYPE_SIGNALFD = 6,
    FD_TYPE_MEMFD    = 7,
    FD_TYPE_DRM_BUF  = 8,
} fd_type_t;

typedef struct file_desc {
    fd_type_t         type;
    uint32_t          flags;
    uint64_t          offset;
    vfs_node_t       *vnode;
    void             *priv;
    spinlock_t        lock;
    volatile uint32_t refcount;
} file_desc_t;

struct process;

void         vfs_init(void);
vfs_node_t *vfs_root(void);
void        vfs_node_build_path(vfs_node_t *node, char *buf, size_t cap);

int          vfs_resolve(const char *cwd, const char *path, bool follow_final_symlink,
                         vfs_node_t **out_node);
int          vfs_open_at(struct process *proc, int dirfd, const char *path,
                         uint32_t flags, mode_t mode, file_desc_t **out_fd);
ssize_t      vfs_read_fd(file_desc_t *fd, void *buf, size_t count);
ssize_t      vfs_write_fd(file_desc_t *fd, const void *buf, size_t count);
off_t        vfs_lseek_fd(file_desc_t *fd, off_t offset, int whence);
int          vfs_stat_node(vfs_node_t *node, struct linux_stat *st);
void         vfs_close_fd(file_desc_t *fd);
file_desc_t *vfs_dup_fd(file_desc_t *fd);

int          proc_alloc_fd(struct process *proc, file_desc_t *fdesc, int min_fd, uint32_t fd_flags);
file_desc_t *proc_get_fd(struct process *proc, int fd);
int          proc_close_fd(struct process *proc, int fd);

/* Ramfs & Devfs & Mutating VFS helpers */
vfs_node_t  *ramfs_create_root(void);
vfs_node_t  *ramfs_add_file_bytes(const char *path, const void *data, size_t len, mode_t mode);
int          vfs_mkdir_p(const char *path, mode_t mode);
int          vfs_unlink_at(struct process *proc, int dirfd, const char *path, int flags);
int          vfs_symlink_at(struct process *proc, const char *target, int newdirfd, const char *linkpath);
int          vfs_link_at(struct process *proc, int olddirfd, const char *oldpath,
                         int newdirfd, const char *newpath, int flags);
int          vfs_rename_at(struct process *proc, int olddirfd, const char *oldpath,
                           int newdirfd, const char *newpath, unsigned int flags);
int          vfs_mknod_at(struct process *proc, int dirfd, const char *path, mode_t mode, dev_t dev);
int          vfs_umount_path(struct process *proc, const char *path);
int          devfs_register_device(const char *rel_path, mode_t mode, dev_t rdev,
                                   const struct vfs_ops *ops, void *priv);

/* Block-backed Ext2/Ext3/Ext4 (`lwext4`) & FAT32/exFAT (`fatfs`) mounts */
struct block_device;
int          ext4_try_mount(struct block_device *bdev, const char *mount_path);
int          fat_try_mount(struct block_device *bdev, const char *mount_path);

/* Procfs & Sysfs initialization */
void         procfs_init(void);
void         sysfs_init(void);

/* Initramfs USTAR tar archive extractor (from Limine boot modules) */
int          ustar_extract_to_vfs(const void *archive, size_t size);

#endif /* ROTEX_FS_VFS_H */
