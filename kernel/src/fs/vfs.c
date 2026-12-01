/*
 * RotexOS - Virtual File System (VFS), Ramfs, Devfs, Procfs, Sysfs & USTAR Initramfs
 *
 * Implements hierarchical path resolution, symlinks, mountpoint traversal,
 * file descriptors, character/block device nodes, `/proc` + `/sys` virtual trees
 * (required by `glibc`, `systemd`, `udev`, `libdrm`, `libinput`, `Mesa`, `Qt6`),
 * and USTAR initramfs extraction.
 */

#include <fs/vfs.h>
#include <mm/heap.h>
#include <mm/vmm.h>
#include <mm/pmm.h>
#include <sched/sched.h>
#include <arch/x86_64/cpu.h>
#include <arch/x86_64/apic.h>
#include <arch/x86_64/smp.h>
#include <sys/sys_drv.h>
#include <subsys/subsys.h>
#include <rotex/string.h>
#include <rotex/klog.h>

static vfs_node_t *g_vfs_root = NULL;
static volatile ino_t g_next_ino = 2;

/* ==========================================================================
 * In-Memory Ramfs / Tmpfs Node Implementation
 * ========================================================================== */

struct ramfs_data {
    uint8_t *buf;
    size_t   capacity;
    char    *symlink_target;
};

static struct vfs_ops g_ramfs_ops;

static vfs_node_t *alloc_vnode(const char *name, mode_t mode, const struct vfs_ops *ops) {
    vfs_node_t *n = kzalloc(sizeof(vfs_node_t));
    if (!n) return NULL;
    strlcpy(n->name, name ? name : "", sizeof(n->name));
    n->ino = __atomic_fetch_add(&g_next_ino, 1, __ATOMIC_RELAXED);
    n->mode = mode;
    n->mtime = time_realtime_sec();
    n->ops = ops ? ops : &g_ramfs_ops;
    spinlock_init(&n->lock);
    list_init(&n->children);
    list_init(&n->sibling);
    n->refcount = 1;
    return n;
}

static ssize_t ramfs_read(vfs_node_t *node, void *buf, size_t len, uint64_t offset, uint32_t flags) {
    (void)flags;
    if (S_ISDIR(node->mode)) return -EISDIR;
    struct ramfs_data *rd = node->fs_private;
    if (!rd || !rd->buf || offset >= node->size) return 0;
    size_t avail = (size_t)(node->size - offset);
    size_t to_copy = MIN(len, avail);
    memcpy(buf, rd->buf + offset, to_copy);
    return (ssize_t)to_copy;
}

static ssize_t ramfs_write(vfs_node_t *node, const void *buf, size_t len, uint64_t offset, uint32_t flags) {
    (void)flags;
    if (S_ISDIR(node->mode)) return -EISDIR;
    if (len == 0) return 0;

    uint64_t irq = spin_lock_irqsave(&node->lock);
    struct ramfs_data *rd = node->fs_private;
    if (!rd) {
        rd = kzalloc(sizeof(*rd));
        if (!rd) {
            spin_unlock_irqrestore(&node->lock, irq);
            return -ENOMEM;
        }
        node->fs_private = rd;
    }

    size_t end_pos = (size_t)offset + len;
    if (end_pos > rd->capacity) {
        size_t new_cap = MAX(ALIGN_UP(end_pos, 4096), rd->capacity * 2);
        uint8_t *new_buf = krealloc(rd->buf, new_cap);
        if (!new_buf) {
            spin_unlock_irqrestore(&node->lock, irq);
            return -ENOMEM;
        }
        if (new_cap > rd->capacity) {
            memset(new_buf + rd->capacity, 0, new_cap - rd->capacity);
        }
        rd->buf = new_buf;
        rd->capacity = new_cap;
    }

    memcpy(rd->buf + offset, buf, len);
    if (end_pos > node->size) {
        node->size = end_pos;
    }
    node->mtime = time_realtime_sec();
    spin_unlock_irqrestore(&node->lock, irq);
    return (ssize_t)len;
}

static int ramfs_truncate(vfs_node_t *node, uint64_t new_size) {
    uint64_t irq = spin_lock_irqsave(&node->lock);
    struct ramfs_data *rd = node->fs_private;
    if (!rd && new_size > 0) {
        rd = kzalloc(sizeof(*rd));
        if (!rd) {
            spin_unlock_irqrestore(&node->lock, irq);
            return -ENOMEM;
        }
        node->fs_private = rd;
    }
    if (rd && new_size > rd->capacity) {
        size_t new_cap = ALIGN_UP((size_t)new_size, 4096);
        uint8_t *nb = krealloc(rd->buf, new_cap);
        if (!nb) {
            spin_unlock_irqrestore(&node->lock, irq);
            return -ENOMEM;
        }
        memset(nb + rd->capacity, 0, new_cap - rd->capacity);
        rd->buf = nb;
        rd->capacity = new_cap;
    } else if (rd && new_size < node->size && rd->buf) {
        memset(rd->buf + new_size, 0, (size_t)(node->size - new_size));
    }
    node->size = new_size;
    spin_unlock_irqrestore(&node->lock, irq);
    return 0;
}

static vfs_node_t *ramfs_lookup(vfs_node_t *dir, const char *name) {
    if (!S_ISDIR(dir->mode)) return NULL;
    uint64_t irq = spin_lock_irqsave(&dir->lock);
    vfs_node_t *child;
    list_for_each_entry(child, &dir->children, sibling) {
        if (strcmp(child->name, name) == 0) {
            spin_unlock_irqrestore(&dir->lock, irq);
            return child->mounted_root ? child->mounted_root : child;
        }
    }
    spin_unlock_irqrestore(&dir->lock, irq);
    return NULL;
}

static int ramfs_readdir(vfs_node_t *dir, size_t index, struct vfs_dirent *out) {
    if (!S_ISDIR(dir->mode)) return -ENOTDIR;
    if (index == 0) {
        out->ino = dir->ino;
        out->type = 4; /* DT_DIR */
        strlcpy(out->name, ".", sizeof(out->name));
        return 0;
    }
    if (index == 1) {
        out->ino = dir->parent ? dir->parent->ino : dir->ino;
        out->type = 4;
        strlcpy(out->name, "..", sizeof(out->name));
        return 0;
    }

    size_t target = index - 2;
    size_t cur = 0;
    uint64_t irq = spin_lock_irqsave(&dir->lock);
    vfs_node_t *child;
    list_for_each_entry(child, &dir->children, sibling) {
        if (cur == target) {
            out->ino = child->ino;
            if (S_ISDIR(child->mode))      out->type = 4;
            else if (S_ISLNK(child->mode)) out->type = 10;
            else if (S_ISCHR(child->mode)) out->type = 2;
            else if (S_ISBLK(child->mode)) out->type = 6;
            else                           out->type = 8; /* DT_REG */
            strlcpy(out->name, child->name, sizeof(out->name));
            spin_unlock_irqrestore(&dir->lock, irq);
            return 0;
        }
        cur++;
    }
    spin_unlock_irqrestore(&dir->lock, irq);
    return -ENOENT;
}

static int ramfs_create_child(vfs_node_t *dir, const char *name, mode_t mode, vfs_node_t **out) {
    if (!S_ISDIR(dir->mode)) return -ENOTDIR;
    if (ramfs_lookup(dir, name)) return -EEXIST;

    vfs_node_t *n = alloc_vnode(name, mode, &g_ramfs_ops);
    if (!n) return -ENOMEM;
    n->parent = dir;

    uint64_t irq = spin_lock_irqsave(&dir->lock);
    list_add_tail(&n->sibling, &dir->children);
    spin_unlock_irqrestore(&dir->lock, irq);

    if (out) *out = n;
    return 0;
}

static int ramfs_create(vfs_node_t *dir, const char *name, mode_t mode, vfs_node_t **out) {
    return ramfs_create_child(dir, name, (mode & 07777U) | S_IFREG, out);
}

static int ramfs_mkdir(vfs_node_t *dir, const char *name, mode_t mode, vfs_node_t **out) {
    return ramfs_create_child(dir, name, (mode & 07777U) | S_IFDIR, out);
}

static int ramfs_symlink(vfs_node_t *dir, const char *name, const char *target) {
    vfs_node_t *n = NULL;
    int rc = ramfs_create_child(dir, name, S_IFLNK | 0777, &n);
    if (rc < 0) return rc;
    struct ramfs_data *rd = kzalloc(sizeof(*rd));
    if (!rd) return -ENOMEM;
    rd->symlink_target = kstrdup(target);
    n->fs_private = rd;
    n->size = strlen(target);
    return 0;
}

static ssize_t ramfs_readlink(vfs_node_t *node, char *buf, size_t bufsz) {
    if (!S_ISLNK(node->mode)) return -EINVAL;
    struct ramfs_data *rd = node->fs_private;
    if (!rd || !rd->symlink_target) return -EINVAL;
    size_t len = MIN(strlen(rd->symlink_target), bufsz);
    memcpy(buf, rd->symlink_target, len);
    return (ssize_t)len;
}

static int ramfs_unlink(vfs_node_t *dir, const char *name) {
    if (!S_ISDIR(dir->mode)) return -ENOTDIR;
    uint64_t irq = spin_lock_irqsave(&dir->lock);
    vfs_node_t *child, *tmp;
    list_for_each_entry_safe(child, tmp, &dir->children, sibling) {
        if (strcmp(child->name, name) == 0) {
            list_del(&child->sibling);
            spin_unlock_irqrestore(&dir->lock, irq);
            return 0;
        }
    }
    spin_unlock_irqrestore(&dir->lock, irq);
    return -ENOENT;
}

static short ramfs_poll(vfs_node_t *node, short events) {
    (void)node;
    return events & (POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM);
}

static struct vfs_ops g_ramfs_ops = {
    .read     = ramfs_read,
    .write    = ramfs_write,
    .readdir  = ramfs_readdir,
    .lookup   = ramfs_lookup,
    .create   = ramfs_create,
    .mkdir    = ramfs_mkdir,
    .symlink  = ramfs_symlink,
    .readlink = ramfs_readlink,
    .unlink   = ramfs_unlink,
    .truncate = ramfs_truncate,
    .poll     = ramfs_poll,
};

vfs_node_t *ramfs_create_root(void) {
    vfs_node_t *r = alloc_vnode("", S_IFDIR | 0755, &g_ramfs_ops);
    if (r) r->parent = r;
    return r;
}

/* ==========================================================================
 * Path Resolution & Core VFS Operations
 * ========================================================================== */

static int vfs_resolve_depth(const char *cwd, const char *path, bool follow_last,
                             int depth, vfs_node_t **out_node) {
    if (!path || !out_node) return -EINVAL;
    if (depth > 8) return -ELOOP;

    vfs_node_t *cur = g_vfs_root;
    if (path[0] != '/' && cwd && cwd[0] == '/') {
        if (vfs_resolve_depth("/", cwd, true, depth + 1, &cur) < 0) {
            cur = g_vfs_root;
        }
    }

    if (cur->mounted_root) cur = cur->mounted_root;

    const char *p = path;
    while (*p == '/') p++;
    if (*p == '\0') {
        *out_node = cur;
        return 0;
    }

    char comp[VFS_NAME_MAX + 1];
    while (*p) {
        size_t len = 0;
        while (p[len] && p[len] != '/') {
            if (len >= VFS_NAME_MAX) return -ENAMETOOLONG;
            comp[len] = p[len];
            len++;
        }
        comp[len] = '\0';
        p += len;
        while (*p == '/') p++;
        bool is_last = (*p == '\0');

        if (strcmp(comp, ".") == 0) {
            continue;
        }
        if (strcmp(comp, "..") == 0) {
            if (cur->parent) cur = cur->parent;
            continue;
        }

        if (!cur->ops || !cur->ops->lookup) return -ENOTDIR;
        vfs_node_t *next = cur->ops->lookup(cur, comp);
        if (!next) return -ENOENT;
        if (next->mounted_root) next = next->mounted_root;

        if (S_ISLNK(next->mode) && (!is_last || follow_last)) {
            char target[VFS_PATH_MAX];
            if (!next->ops || !next->ops->readlink) return -EINVAL;
            ssize_t tlen = next->ops->readlink(next, target, sizeof(target) - 1);
            if (tlen < 0) return (int)tlen;
            target[tlen] = '\0';

            vfs_node_t *sym_resolved = NULL;
            /* Resolve relative symlink from `cur` */
            if (target[0] == '/') {
                int rc = vfs_resolve_depth("/", target, true, depth + 1, &sym_resolved);
                if (rc < 0) return rc;
            } else {
                /* Simple single-component or relative lookup from current dir */
                sym_resolved = cur->ops->lookup(cur, target);
                if (!sym_resolved) {
                    int rc = vfs_resolve_depth("/", target, true, depth + 1, &sym_resolved);
                    if (rc < 0) return rc;
                }
            }
            next = sym_resolved;
        }

        cur = next;
    }

    *out_node = cur;
    return 0;
}

int vfs_resolve(const char *cwd, const char *path, bool follow_final_symlink,
                vfs_node_t **out_node) {
    return vfs_resolve_depth(cwd ? cwd : "/", path, follow_final_symlink, 0, out_node);
}

static int split_parent_and_base(const char *cwd, const char *path,
                                 vfs_node_t **out_parent, char *out_base) {
    char clean[VFS_PATH_MAX];
    strlcpy(clean, path, sizeof(clean));
    size_t len = strlen(clean);
    while (len > 1 && clean[len - 1] == '/') {
        clean[--len] = '\0';
    }

    char *slash = strrchr(clean, '/');
    if (!slash) {
        strlcpy(out_base, clean, VFS_NAME_MAX + 1);
        return vfs_resolve(cwd, ".", true, out_parent);
    }

    strlcpy(out_base, slash + 1, VFS_NAME_MAX + 1);
    if (slash == clean) {
        return vfs_resolve(cwd, "/", true, out_parent);
    }
    *slash = '\0';
    return vfs_resolve(cwd, clean, true, out_parent);
}

int vfs_mkdir_p(const char *path, mode_t mode) {
    if (!path || path[0] != '/') return -EINVAL;
    char partial[VFS_PATH_MAX];
    size_t plen = 0;
    const char *p = path;

    while (*p) {
        while (*p == '/') {
            if (plen == 0 || partial[plen - 1] != '/') {
                partial[plen++] = '/';
            }
            p++;
        }
        if (*p == '\0') break;
        while (*p && *p != '/' && plen + 1 < sizeof(partial)) {
            partial[plen++] = *p++;
        }
        partial[plen] = '\0';

        vfs_node_t *existing = NULL;
        if (vfs_resolve("/", partial, true, &existing) < 0) {
            vfs_node_t *parent = NULL;
            char base[VFS_NAME_MAX + 1];
            int rc = split_parent_and_base("/", partial, &parent, base);
            if (rc < 0) return rc;
            if (!parent->ops || !parent->ops->mkdir) return -EROFS;
            rc = parent->ops->mkdir(parent, base, mode, NULL);
            if (rc < 0 && rc != -EEXIST) return rc;
        }
    }
    return 0;
}

vfs_node_t *ramfs_add_file_bytes(const char *path, const void *data, size_t len, mode_t mode) {
    vfs_node_t *parent = NULL;
    char base[VFS_NAME_MAX + 1];

    /* Ensure parent directories exist */
    char dirpath[VFS_PATH_MAX];
    strlcpy(dirpath, path, sizeof(dirpath));
    char *slash = strrchr(dirpath, '/');
    if (slash && slash != dirpath) {
        *slash = '\0';
        vfs_mkdir_p(dirpath, 0755);
    }

    if (split_parent_and_base("/", path, &parent, base) < 0 || !parent) {
        return NULL;
    }

    vfs_node_t *node = parent->ops->lookup ? parent->ops->lookup(parent, base) : NULL;
    if (!node) {
        if (!parent->ops->create || parent->ops->create(parent, base, mode, &node) < 0) {
            return NULL;
        }
    }
    if (data && len > 0 && node->ops && node->ops->write) {
        node->ops->write(node, data, len, 0, 0);
    }
    return node;
}

int devfs_register_device(const char *rel_path, mode_t mode, dev_t rdev,
                          const struct vfs_ops *ops, void *priv) {
    char full_path[VFS_PATH_MAX];
    snprintf(full_path, sizeof(full_path), "/dev/%s", rel_path);

    char dirpath[VFS_PATH_MAX];
    strlcpy(dirpath, full_path, sizeof(dirpath));
    char *slash = strrchr(dirpath, '/');
    if (slash && slash != dirpath) {
        *slash = '\0';
        vfs_mkdir_p(dirpath, 0755);
    }

    vfs_node_t *parent = NULL;
    char base[VFS_NAME_MAX + 1];
    int rc = split_parent_and_base("/", full_path, &parent, base);
    if (rc < 0) return rc;

    vfs_node_t *devnode = alloc_vnode(base, mode, ops);
    if (!devnode) return -ENOMEM;
    devnode->rdev = rdev;
    devnode->fs_private = priv;
    devnode->parent = parent;

    uint64_t irq = spin_lock_irqsave(&parent->lock);
    list_add_tail(&devnode->sibling, &parent->children);
    spin_unlock_irqrestore(&parent->lock, irq);
    return 0;
}

/* ==========================================================================
 * Standard `/dev` Character Devices (`null`, `zero`, `urandom`, `console`, `tty`)
 * ========================================================================== */

static ssize_t dev_null_read(vfs_node_t *n, void *b, size_t l, uint64_t o, uint32_t f) {
    (void)n; (void)b; (void)l; (void)o; (void)f;
    return 0;
}
static ssize_t dev_null_write(vfs_node_t *n, const void *b, size_t l, uint64_t o, uint32_t f) {
    (void)n; (void)b; (void)o; (void)f;
    return (ssize_t)l;
}
static ssize_t dev_zero_read(vfs_node_t *n, void *b, size_t l, uint64_t o, uint32_t f) {
    (void)n; (void)o; (void)f;
    memset(b, 0, l);
    return (ssize_t)l;
}
static ssize_t dev_urandom_read(vfs_node_t *n, void *b, size_t l, uint64_t o, uint32_t f) {
    (void)n; (void)o; (void)f;
    uint8_t *out = b;
    uint64_t seed = rdtsc() ^ 0x9E3779B97F4A7C15ULL;
    for (size_t i = 0; i < l; i++) {
        seed ^= seed >> 12;
        seed ^= seed << 25;
        seed ^= seed >> 27;
        out[i] = (uint8_t)((seed * 0x2545F4914F6CDD1DULL) >> 56);
    }
    return (ssize_t)l;
}

/* Console / TTY ring buffer with POSIX `termios` line discipline (`ICANON` + `ECHO`)
 * so `bash`, `busybox ash/sh`, and raw programs (`init`, editors, Wayland) all work! */
#define TTY_RX_BUF_SIZE 4096
static char         g_tty_rx_buf[TTY_RX_BUF_SIZE];
static size_t       g_tty_rx_head = 0;
static size_t       g_tty_rx_tail = 0;
static char         g_tty_canon_line[1024];
static size_t       g_tty_canon_len = 0;
static spinlock_t   g_tty_lock = SPINLOCK_INIT;
static ksemaphore_t g_tty_sem;
static pid_t        g_tty_fg_pgrp = 1;

struct linux_termios {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[19];
};

static struct linux_termios g_tty_termios = {
    .c_iflag = 0x0500U, /* ICRNL | IXON */
    .c_oflag = 0x0005U, /* OPOST | ONLCR */
    .c_cflag = 0x00BFU, /* CS8 | CREAD | B38400 */
    .c_lflag = 0x8A3BU, /* ISIG | ICANON | ECHO | ECHOE | ECHOK | IEXTEN | ECHOCTL | ECHOKE */
    .c_line  = 0,
    .c_cc    = { 3, 28, 127, 21, 4, 0, 1, 0, 17, 19, 26, 0, 18, 15, 23, 22, 0, 0, 0 }
};

void tty_console_push_char(char c) {
    uint8_t uc = (uint8_t)c;
    /* Reject NUL and floating-bus `0xFF` (`■` in CP437!) */
    if (uc == 0x00 || uc == 0xFF) return;

    bool icrnl  = (g_tty_termios.c_iflag & 0x0100U) != 0;
    bool icanon = (g_tty_termios.c_lflag & 0x0002U) != 0;
    bool echo   = (g_tty_termios.c_lflag & 0x0008U) != 0;

    if (c == '\r' && icrnl) c = '\n';

    if (icanon) {
        if (uc == 0x08 || uc == 0x7F) {
            uint64_t irq = spin_lock_irqsave(&g_tty_lock);
            if (g_tty_canon_len > 0) {
                g_tty_canon_len--;
                spin_unlock_irqrestore(&g_tty_lock, irq);
                if (echo) klog_write_raw("\b \b", 3);
            } else {
                spin_unlock_irqrestore(&g_tty_lock, irq);
            }
            return;
        }
        if (uc == 0x15) { /* Ctrl+U: kill line */
            uint64_t irq = spin_lock_irqsave(&g_tty_lock);
            size_t n_erase = g_tty_canon_len;
            g_tty_canon_len = 0;
            spin_unlock_irqrestore(&g_tty_lock, irq);
            if (echo) {
                while (n_erase-- > 0) klog_write_raw("\b \b", 3);
            }
            return;
        }
        if (uc == 0x04) { /* Ctrl+D: EOF */
            uint64_t irq = spin_lock_irqsave(&g_tty_lock);
            for (size_t i = 0; i < g_tty_canon_len; i++) {
                size_t next = (g_tty_rx_head + 1) % TTY_RX_BUF_SIZE;
                if (next != g_tty_rx_tail) {
                    g_tty_rx_buf[g_tty_rx_head] = g_tty_canon_line[i];
                    g_tty_rx_head = next;
                }
            }
            g_tty_canon_len = 0;
            spin_unlock_irqrestore(&g_tty_lock, irq);
            ksem_signal(&g_tty_sem);
            return;
        }

        if (echo) {
            if (c == '\n') klog_write_raw("\n", 1);
            else if ((uint8_t)c >= 0x20 || c == '\t') klog_write_raw(&c, 1);
        }

        uint64_t irq = spin_lock_irqsave(&g_tty_lock);
        if (g_tty_canon_len + 1 < sizeof(g_tty_canon_line)) {
            g_tty_canon_line[g_tty_canon_len++] = c;
        }
        if (c == '\n' || g_tty_canon_len + 1 >= sizeof(g_tty_canon_line)) {
            for (size_t i = 0; i < g_tty_canon_len; i++) {
                size_t next = (g_tty_rx_head + 1) % TTY_RX_BUF_SIZE;
                if (next != g_tty_rx_tail) {
                    g_tty_rx_buf[g_tty_rx_head] = g_tty_canon_line[i];
                    g_tty_rx_head = next;
                }
            }
            g_tty_canon_len = 0;
            spin_unlock_irqrestore(&g_tty_lock, irq);
            ksem_signal(&g_tty_sem);
            return;
        }
        spin_unlock_irqrestore(&g_tty_lock, irq);
        return;
    }

    /* Raw / non-canonical mode (e.g. bash readline, vim, Wayland) */
    if (echo) {
        if (c == '\n') klog_write_raw("\n", 1);
        else if ((uint8_t)c >= 0x20) klog_write_raw(&c, 1);
    }
    uint64_t irq = spin_lock_irqsave(&g_tty_lock);
    size_t next = (g_tty_rx_head + 1) % TTY_RX_BUF_SIZE;
    if (next != g_tty_rx_tail) {
        g_tty_rx_buf[g_tty_rx_head] = c;
        g_tty_rx_head = next;
        spin_unlock_irqrestore(&g_tty_lock, irq);
        ksem_signal(&g_tty_sem);
        return;
    }
    spin_unlock_irqrestore(&g_tty_lock, irq);
}

static ssize_t dev_tty_read(vfs_node_t *n, void *buf, size_t len, uint64_t o, uint32_t flags) {
    (void)n; (void)o;
    if (len == 0) return 0;
    char *dst = buf;
    size_t count = 0;

    while (count < len) {
        /* Poll COM1 RX ONLY when `klog_has_serial()` confirmed a real 16550A UART exists!
         * Without this check, laptops like ASUS TUF Gaming F17 read `0xFF` (`■`) on 0x3F8! */
        if (klog_has_serial()) {
            uint8_t lsr = inb(0x3F8 + 5);
            if (lsr != 0xFF && (lsr & 0x01U)) {
                uint8_t sc = inb(0x3F8);
                if (sc != 0x00 && sc != 0xFF) {
                    tty_console_push_char((char)sc);
                }
            }
        }

        uint64_t irq = spin_lock_irqsave(&g_tty_lock);
        if (g_tty_rx_head != g_tty_rx_tail) {
            char c = g_tty_rx_buf[g_tty_rx_tail];
            g_tty_rx_tail = (g_tty_rx_tail + 1) % TTY_RX_BUF_SIZE;
            spin_unlock_irqrestore(&g_tty_lock, irq);
            if ((uint8_t)c == 0xFF) continue;
            dst[count++] = c;
            if (c == '\n') break;
            continue;
        }
        spin_unlock_irqrestore(&g_tty_lock, irq);

        if (count > 0) break;
        if (flags & O_NONBLOCK) return -EAGAIN;
        ksem_wait_timeout(&g_tty_sem, 20);
    }
    return (ssize_t)count;
}

static ssize_t dev_tty_write(vfs_node_t *n, const void *buf, size_t len, uint64_t o, uint32_t f) {
    (void)n; (void)o; (void)f;
    klog_write_raw((const char *)buf, len);
    return (ssize_t)len;
}

static int dev_tty_ioctl(vfs_node_t *n, unsigned long req, unsigned long arg) {
    (void)n;
    if (req == 0x5413 && arg) { /* TIOCGWINSZ */
        struct { uint16_t ws_row, ws_col, ws_xpixel, ws_ypixel; } wsz = { 36, 120, 1280, 800 };
        return copy_to_user((void *)arg, &wsz, sizeof(wsz));
    }
    if (req == 0x5414) { /* TIOCSWINSZ */
        return 0;
    }
    if (req == 0x5401 && arg) { /* TCGETS */
        return copy_to_user((void *)arg, &g_tty_termios, sizeof(g_tty_termios));
    }
    if ((req == 0x5402 || req == 0x5403 || req == 0x5404) && arg) { /* TCSETS / TCSETSW / TCSETSF */
        struct linux_termios nt;
        if (copy_from_user(&nt, (const void *)arg, sizeof(nt)) < 0) return -EFAULT;
        uint64_t irq = spin_lock_irqsave(&g_tty_lock);
        bool was_canon = (g_tty_termios.c_lflag & 0x0002U) != 0;
        bool now_canon = (nt.c_lflag & 0x0002U) != 0;
        if (was_canon && !now_canon && g_tty_canon_len > 0) {
            for (size_t i = 0; i < g_tty_canon_len; i++) {
                size_t next = (g_tty_rx_head + 1) % TTY_RX_BUF_SIZE;
                if (next != g_tty_rx_tail) {
                    g_tty_rx_buf[g_tty_rx_head] = g_tty_canon_line[i];
                    g_tty_rx_head = next;
                }
            }
            g_tty_canon_len = 0;
        }
        g_tty_termios = nt;
        spin_unlock_irqrestore(&g_tty_lock, irq);
        return 0;
    }
    if (req == 0x540F && arg) { /* TIOCGPGRP */
        int pg = (int)g_tty_fg_pgrp;
        return copy_to_user((void *)arg, &pg, sizeof(pg));
    }
    if (req == 0x5410 && arg) { /* TIOCSPGRP */
        int pg = 1;
        if (copy_from_user(&pg, (const void *)arg, sizeof(pg)) == 0) g_tty_fg_pgrp = pg;
        return 0;
    }
    if (req == 0x540E || req == 0x5422) { /* TIOCSCTTY / TIOCGSID */
        if (req == 0x5422 && arg) {
            int sid = 1;
            return copy_to_user((void *)arg, &sid, sizeof(sid));
        }
        return 0;
    }
    return -ENOTTY;
}

static short dev_tty_poll(vfs_node_t *n, short events) {
    (void)n;
    short rev = POLLOUT | POLLWRNORM;
    bool com1_rx = klog_has_serial() && ({ uint8_t lsr = inb(0x3F8 + 5); lsr != 0xFF && (lsr & 0x01); });
    if (g_tty_rx_head != g_tty_rx_tail || com1_rx) {
        rev |= POLLIN | POLLRDNORM;
    }
    return rev & events;
}

static const struct vfs_ops g_dev_null_ops    = { .read = dev_null_read,    .write = dev_null_write, .poll = ramfs_poll };
static const struct vfs_ops g_dev_zero_ops    = { .read = dev_zero_read,    .write = dev_null_write, .poll = ramfs_poll };
static const struct vfs_ops g_dev_urandom_ops = { .read = dev_urandom_read, .write = dev_null_write, .poll = ramfs_poll };
static const struct vfs_ops g_dev_tty_ops     = { .read = dev_tty_read,     .write = dev_tty_write,  .ioctl = dev_tty_ioctl, .poll = dev_tty_poll };

/* ==========================================================================
 * Pseudo-Terminal Subsystem (`/dev/ptmx` + `/dev/pts/0..15`)
 * Enables `tmux`, `screen`, `mc`, `sshd`, and Wayland terminal emulators!
 * ========================================================================== */

#define MAX_PTY_PAIRS 16
#define PTY_RING_CAP  8192

struct pty_pair {
    bool                 allocated;
    bool                 locked;
    int                  index;
    spinlock_t           lock;
    struct linux_termios termios;
    uint16_t             ws_row, ws_col, ws_xpixel, ws_ypixel;
    pid_t                fg_pgrp;

    /* Master -> Slave (`m2s`, keyboard input into terminal shell) */
    uint8_t              m2s_buf[PTY_RING_CAP];
    size_t               m2s_head, m2s_tail, m2s_used;
    ksemaphore_t         m2s_sem;

    /* Slave -> Master (`s2m`, terminal output rendered by emulator) */
    uint8_t              s2m_buf[PTY_RING_CAP];
    size_t               s2m_head, s2m_tail, s2m_used;
    ksemaphore_t         s2m_sem;

    volatile uint32_t    master_open;
};

static struct pty_pair g_ptys[MAX_PTY_PAIRS];

static void pty_ring_push(uint8_t *ring, size_t *head, size_t *used, uint8_t b) {
    if (*used < PTY_RING_CAP) {
        ring[*head] = b;
        *head = (*head + 1) % PTY_RING_CAP;
        (*used)++;
    }
}

static ssize_t pty_master_read(vfs_node_t *n, void *buf, size_t len, uint64_t o, uint32_t flags) {
    (void)o;
    struct pty_pair *p = n->fs_private;
    if (!p) return -EIO;
    uint8_t *dst = buf;
    size_t got = 0;
    for (;;) {
        uint64_t irq = spin_lock_irqsave(&p->lock);
        while (got < len && p->s2m_used > 0) {
            dst[got++] = p->s2m_buf[p->s2m_tail];
            p->s2m_tail = (p->s2m_tail + 1) % PTY_RING_CAP;
            p->s2m_used--;
        }
        spin_unlock_irqrestore(&p->lock, irq);
        if (got > 0) return (ssize_t)got;
        if (flags & O_NONBLOCK) return -EAGAIN;
        ksem_wait_timeout(&p->s2m_sem, 25);
    }
}

static ssize_t pty_master_write(vfs_node_t *n, const void *buf, size_t len, uint64_t o, uint32_t flags) {
    (void)o; (void)flags;
    struct pty_pair *p = n->fs_private;
    if (!p) return -EIO;
    const uint8_t *src = buf;
    bool icrnl = (p->termios.c_iflag & 0x0100U) != 0;
    bool echo  = (p->termios.c_lflag & 0x0008U) != 0;

    uint64_t irq = spin_lock_irqsave(&p->lock);
    for (size_t i = 0; i < len; i++) {
        uint8_t c = src[i];
        if (c == '\r' && icrnl) c = '\n';
        pty_ring_push(p->m2s_buf, &p->m2s_head, &p->m2s_used, c);
        if (echo) {
            if (c == '\n') pty_ring_push(p->s2m_buf, &p->s2m_head, &p->s2m_used, '\r');
            pty_ring_push(p->s2m_buf, &p->s2m_head, &p->s2m_used, c);
        }
    }
    spin_unlock_irqrestore(&p->lock, irq);
    ksem_signal(&p->m2s_sem);
    if (echo) ksem_signal(&p->s2m_sem);
    return (ssize_t)len;
}

static ssize_t pty_slave_read(vfs_node_t *n, void *buf, size_t len, uint64_t o, uint32_t flags) {
    (void)o;
    struct pty_pair *p = n->fs_private;
    if (!p) return -EIO;
    uint8_t *dst = buf;
    size_t got = 0;
    for (;;) {
        uint64_t irq = spin_lock_irqsave(&p->lock);
        while (got < len && p->m2s_used > 0) {
            uint8_t c = p->m2s_buf[p->m2s_tail];
            p->m2s_tail = (p->m2s_tail + 1) % PTY_RING_CAP;
            p->m2s_used--;
            dst[got++] = c;
            if ((p->termios.c_lflag & 0x0002U) && c == '\n') break;
        }
        bool m_closed = (p->master_open == 0);
        spin_unlock_irqrestore(&p->lock, irq);
        if (got > 0 || m_closed) return (ssize_t)got;
        if (flags & O_NONBLOCK) return -EAGAIN;
        ksem_wait_timeout(&p->m2s_sem, 25);
    }
}

static ssize_t pty_slave_write(vfs_node_t *n, const void *buf, size_t len, uint64_t o, uint32_t flags) {
    (void)o; (void)flags;
    struct pty_pair *p = n->fs_private;
    if (!p) return -EIO;
    const uint8_t *src = buf;
    bool onlcr = (p->termios.c_oflag & 0x0004U) != 0;

    uint64_t irq = spin_lock_irqsave(&p->lock);
    for (size_t i = 0; i < len; i++) {
        if (src[i] == '\n' && onlcr) {
            pty_ring_push(p->s2m_buf, &p->s2m_head, &p->s2m_used, '\r');
        }
        pty_ring_push(p->s2m_buf, &p->s2m_head, &p->s2m_used, src[i]);
    }
    spin_unlock_irqrestore(&p->lock, irq);
    ksem_signal(&p->s2m_sem);
    return (ssize_t)len;
}

static int pty_common_ioctl(vfs_node_t *n, unsigned long req, unsigned long arg) {
    struct pty_pair *p = n->fs_private;
    if (!p) return -ENOTTY;
    if (req == 0x80045430UL && arg) { /* TIOCGPTN */
        uint32_t num = (uint32_t)p->index;
        return copy_to_user((void *)arg, &num, 4);
    }
    if (req == 0x40045431UL) { /* TIOCSPTLCK */
        p->locked = false;
        return 0;
    }
    if (req == 0x5413UL && arg) { /* TIOCGWINSZ */
        uint16_t wsz[4] = { p->ws_row, p->ws_col, p->ws_xpixel, p->ws_ypixel };
        return copy_to_user((void *)arg, wsz, sizeof(wsz));
    }
    if (req == 0x5414UL && arg) { /* TIOCSWINSZ */
        uint16_t wsz[4];
        if (copy_from_user(wsz, (const void *)arg, sizeof(wsz)) == 0) {
            p->ws_row = wsz[0]; p->ws_col = wsz[1]; p->ws_xpixel = wsz[2]; p->ws_ypixel = wsz[3];
        }
        return 0;
    }
    if (req == 0x5401UL && arg) { /* TCGETS */
        return copy_to_user((void *)arg, &p->termios, sizeof(p->termios));
    }
    if ((req == 0x5402UL || req == 0x5403UL || req == 0x5404UL) && arg) {
        return copy_from_user(&p->termios, (const void *)arg, sizeof(p->termios));
    }
    if (req == 0x540FUL && arg) {
        int pg = (int)p->fg_pgrp;
        return copy_to_user((void *)arg, &pg, 4);
    }
    if (req == 0x5410UL && arg) {
        int pg = 1;
        if (copy_from_user(&pg, (const void *)arg, 4) == 0) p->fg_pgrp = pg;
        return 0;
    }
    if (req == 0x540EUL) return 0; /* TIOCSCTTY */
    return -ENOTTY;
}

static short pty_master_poll(vfs_node_t *n, short events) {
    struct pty_pair *p = n->fs_private;
    short rev = POLLOUT | POLLWRNORM;
    if (p && p->s2m_used > 0) rev |= POLLIN | POLLRDNORM;
    return rev & events;
}

static short pty_slave_poll(vfs_node_t *n, short events) {
    struct pty_pair *p = n->fs_private;
    short rev = POLLOUT | POLLWRNORM;
    if (p && p->m2s_used > 0) rev |= POLLIN | POLLRDNORM;
    if (p && p->master_open == 0) rev |= POLLHUP;
    return rev & events;
}

static int pty_master_close(vfs_node_t *n) {
    struct pty_pair *p = n->fs_private;
    if (p) {
        p->master_open = 0;
        p->allocated = false;
        ksem_signal(&p->m2s_sem);
    }
    return 0;
}

static const struct vfs_ops g_pty_master_ops = {
    .read = pty_master_read, .write = pty_master_write, .ioctl = pty_common_ioctl,
    .poll = pty_master_poll, .close = pty_master_close,
};

static const struct vfs_ops g_pty_slave_ops = {
    .read = pty_slave_read, .write = pty_slave_write, .ioctl = pty_common_ioctl,
    .poll = pty_slave_poll,
};

static int ptmx_allocate_master(file_desc_t **out_fd, uint32_t flags) {
    for (int i = 0; i < MAX_PTY_PAIRS; i++) {
        if (!g_ptys[i].allocated) {
            struct pty_pair *p = &g_ptys[i];
            memset(p, 0, sizeof(*p));
            p->allocated = true;
            p->index = i;
            spinlock_init(&p->lock);
            ksem_init(&p->m2s_sem, 0);
            ksem_init(&p->s2m_sem, 0);
            p->termios = g_tty_termios;
            p->ws_row = 30; p->ws_col = 100; p->ws_xpixel = 800; p->ws_ypixel = 480;
            p->fg_pgrp = 1;
            p->master_open = 1;

            char pts_name[24];
            snprintf(pts_name, sizeof(pts_name), "pts/%d", i);
            devfs_register_device(pts_name, S_IFCHR | 0620, (136ULL << 8) | i, &g_pty_slave_ops, p);

            vfs_node_t *mnode = alloc_vnode("ptmx", S_IFCHR | 0666, &g_pty_master_ops);
            file_desc_t *fd = kzalloc(sizeof(file_desc_t));
            if (!mnode || !fd) return -ENOMEM;
            mnode->fs_private = p;
            fd->type = FD_TYPE_VNODE;
            fd->flags = flags;
            fd->vnode = mnode;
            fd->refcount = 1;
            *out_fd = fd;
            return 0;
        }
    }
    return -ENOSPC;
}

/* ==========================================================================
 * Procfs (`/proc`) & Sysfs (`/sys`) Generators
 * ========================================================================== */

static ssize_t proc_dynamic_read(vfs_node_t *node, void *buf, size_t len, uint64_t offset, uint32_t flags) {
    (void)flags;
    char tmp[2048];
    int n = 0;
    const char *kind = (const char *)node->fs_private;

    if (strcmp(kind, "version") == 0) {
        n = snprintf(tmp, sizeof(tmp),
                     "Linux version 6.12.0-rotexos-x86_64 (rotex@arena) "
                     "(GCC 12.2, Ring-3 .sys Hybrid Architecture, uACPI) #1 SMP PREEMPT\n");
    } else if (strcmp(kind, "meminfo") == 0) {
        uint64_t tot_kb  = pmm_total_bytes() / 1024ULL;
        uint64_t free_kb = pmm_free_bytes() / 1024ULL;
        n = snprintf(tmp, sizeof(tmp),
                     "MemTotal:       %8llu kB\n"
                     "MemFree:        %8llu kB\n"
                     "MemAvailable:   %8llu kB\n"
                     "Buffers:            4096 kB\n"
                     "Cached:            16384 kB\n"
                     "SwapTotal:             0 kB\n"
                     "SwapFree:              0 kB\n",
                     (unsigned long long)tot_kb,
                     (unsigned long long)free_kb,
                     (unsigned long long)free_kb);
    } else if (strcmp(kind, "cpuinfo") == 0) {
        uint32_t online = smp_online_cpu_count();
        for (uint32_t c = 0; c < online && (size_t)n + 256 < sizeof(tmp); c++) {
            n += snprintf(tmp + n, sizeof(tmp) - (size_t)n,
                          "processor\t: %u\n"
                          "vendor_id\t: %s\n"
                          "model name\t: %s\n"
                          "cpu MHz\t\t: 2400.000\n"
                          "flags\t\t: fpu sse sse2 %s %s syscall nx lm\n\n",
                          c, g_cpu_features.vendor, g_cpu_features.brand,
                          g_cpu_features.has_sse4_2 ? "sse4_1 sse4_2" : "",
                          g_cpu_features.has_avx ? "avx" : "");
        }
    } else if (strcmp(kind, "mounts") == 0) {
        n = snprintf(tmp, sizeof(tmp),
                     "rootfs / rootfs rw 0 0\n"
                     "devtmpfs /dev devtmpfs rw,mode=755 0 0\n"
                     "proc /proc proc rw,nosuid,nodev,noexec 0 0\n"
                     "sysfs /sys sysfs rw,nosuid,nodev,noexec 0 0\n"
                     "tmpfs /run tmpfs rw,mode=755 0 0\n"
                     "tmpfs /tmp tmpfs rw,mode=1777 0 0\n");
    } else if (strcmp(kind, "cmdline") == 0) {
        n = snprintf(tmp, sizeof(tmp), "root=/dev/sda1 rw quiet rotex.ring3_pot=1\n");
    } else if (strcmp(kind, "modules") == 0) {
        n = sys_drv_format_proc_modules(tmp, sizeof(tmp));
    } else if (strcmp(kind, "usb_devs") == 0) {
        n = usb_format_proc_devices(tmp, sizeof(tmp));
    } else if (strcmp(kind, "net_dev") == 0) {
        n = net_format_proc_dev(tmp, sizeof(tmp));
    } else if (strcmp(kind, "acpi_info") == 0) {
        extern int acpi_format_proc_info(char *buf, size_t max_len);
        n = acpi_format_proc_info(tmp, sizeof(tmp));
    }

    if (n <= 0 || offset >= (uint64_t)n) return 0;
    size_t to_copy = MIN(len, (size_t)n - (size_t)offset);
    memcpy(buf, tmp + offset, to_copy);
    return (ssize_t)to_copy;
}

static const struct vfs_ops g_proc_file_ops = {
    .read = proc_dynamic_read,
    .poll = ramfs_poll,
};

static void register_proc_entry_at(const char *dir_path, const char *name, const char *tag) {
    vfs_node_t *proc_dir = NULL;
    if (vfs_resolve("/", dir_path, true, &proc_dir) < 0) return;
    vfs_node_t *node = alloc_vnode(name, S_IFREG | 0444, &g_proc_file_ops);
    if (!node) return;
    node->fs_private = (void *)tag;
    node->parent = proc_dir;
    list_add_tail(&node->sibling, &proc_dir->children);
}

static void register_proc_entry(const char *name, const char *tag) {
    register_proc_entry_at("/proc", name, tag);
}

void procfs_init(void) {
    vfs_mkdir_p("/proc", 0555);
    vfs_mkdir_p("/proc/self", 0555);
    vfs_mkdir_p("/proc/acpi", 0555);
    vfs_mkdir_p("/proc/net", 0555);
    vfs_mkdir_p("/proc/bus/usb", 0555);
    register_proc_entry("version", "version");
    register_proc_entry("meminfo", "meminfo");
    register_proc_entry("cpuinfo", "cpuinfo");
    register_proc_entry("mounts",  "mounts");
    register_proc_entry("cmdline", "cmdline");
    register_proc_entry("modules", "modules");
    register_proc_entry_at("/proc/acpi", "info", "acpi_info");
    register_proc_entry_at("/proc/net",  "dev",  "net_dev");
    register_proc_entry_at("/proc/bus/usb", "devices", "usb_devs");
}

void sysfs_init(void) {
    vfs_mkdir_p("/sys/bus/pci/devices", 0755);
    vfs_mkdir_p("/sys/bus/usb/devices", 0755);
    vfs_mkdir_p("/sys/class/drm", 0755);
    vfs_mkdir_p("/sys/class/input", 0755);
    vfs_mkdir_p("/sys/class/sound", 0755);
    vfs_mkdir_p("/sys/class/net", 0755);
    vfs_mkdir_p("/sys/class/block", 0755);
    vfs_mkdir_p("/sys/devices/system/cpu", 0755);
}

/* ==========================================================================
 * File Descriptor & Open/Read/Write/Stat Table
 * ========================================================================== */

void vfs_init(void) {
    ksem_init(&g_tty_sem, 0);
    g_vfs_root = ramfs_create_root();
    KASSERT(g_vfs_root != NULL);

    /* Standard FHS hierarchy expected by Arch Linux & KDE Plasma 6 Wayland */
    vfs_mkdir_p("/bin", 0755);
    vfs_mkdir_p("/sbin", 0755);
    vfs_mkdir_p("/usr/bin", 0755);
    vfs_mkdir_p("/usr/lib", 0755);
    vfs_mkdir_p("/lib", 0755);
    vfs_mkdir_p("/lib64", 0755);
    vfs_mkdir_p("/lib/drivers", 0755);
    vfs_mkdir_p("/etc", 0755);
    vfs_mkdir_p("/dev", 0755);
    vfs_mkdir_p("/dev/pts", 0755);
    vfs_mkdir_p("/dev/shm", 01777);
    vfs_mkdir_p("/dev/dri", 0755);
    vfs_mkdir_p("/dev/input", 0755);
    vfs_mkdir_p("/dev/snd", 0755);
    vfs_mkdir_p("/run/user/0", 0700);
    vfs_mkdir_p("/tmp", 01777);
    vfs_mkdir_p("/var/log", 0755);
    vfs_mkdir_p("/root", 0700);
    vfs_mkdir_p("/mnt/arch", 0755);

    devfs_register_device("null",    S_IFCHR | 0666, (1ULL << 8) | 3, &g_dev_null_ops, NULL);
    devfs_register_device("zero",    S_IFCHR | 0666, (1ULL << 8) | 5, &g_dev_zero_ops, NULL);
    devfs_register_device("random",  S_IFCHR | 0666, (1ULL << 8) | 8, &g_dev_urandom_ops, NULL);
    devfs_register_device("urandom", S_IFCHR | 0666, (1ULL << 8) | 9, &g_dev_urandom_ops, NULL);
    devfs_register_device("console", S_IFCHR | 0620, (5ULL << 8) | 1, &g_dev_tty_ops, NULL);
    devfs_register_device("tty",     S_IFCHR | 0666, (5ULL << 8) | 0, &g_dev_tty_ops, NULL);
    devfs_register_device("tty0",    S_IFCHR | 0620, (4ULL << 8) | 0, &g_dev_tty_ops, NULL);
    devfs_register_device("tty1",    S_IFCHR | 0620, (4ULL << 8) | 1, &g_dev_tty_ops, NULL);
    devfs_register_device("tty2",    S_IFCHR | 0620, (4ULL << 8) | 2, &g_dev_tty_ops, NULL);
    devfs_register_device("tty3",    S_IFCHR | 0620, (4ULL << 8) | 3, &g_dev_tty_ops, NULL);
    devfs_register_device("tty4",    S_IFCHR | 0620, (4ULL << 8) | 4, &g_dev_tty_ops, NULL);
    devfs_register_device("ptmx",    S_IFCHR | 0666, (5ULL << 8) | 2, &g_dev_tty_ops, NULL);
    devfs_register_device("ttyS0",   S_IFCHR | 0660, (4ULL << 8) | 64, &g_dev_tty_ops, NULL);

    procfs_init();
    sysfs_init();

    /* Provide baseline `/etc` configuration files for Wayland / XDG / glibc if no disk overrides */
    const char *passwd = "root:x:0:0:root:/root:/bin/sh\n";
    const char *group  = "root:x:0:\nvideo:x:44:root\naudio:x:29:root\ninput:x:104:root\n";
    const char *hosts  = "127.0.0.1 localhost rotexos\n::1 localhost\n";
    const char *os_rel = "NAME=\"RotexOS\"\nID=rotexos\nID_LIKE=arch\nPRETTY_NAME=\"RotexOS (Ring-3 Hybrid / Arch ABI)\"\n";
    ramfs_add_file_bytes("/etc/passwd",     passwd, strlen(passwd), 0644);
    ramfs_add_file_bytes("/etc/group",      group,  strlen(group),  0644);
    ramfs_add_file_bytes("/etc/hosts",      hosts,  strlen(hosts),  0644);
    ramfs_add_file_bytes("/etc/os-release", os_rel, strlen(os_rel), 0644);

    klog(KLOG_INFO, "vfs", "VFS, devtmpfs, procfs, and sysfs hierarchies mounted");
}

vfs_node_t *vfs_root(void) {
    return g_vfs_root;
}

void vfs_node_build_path(vfs_node_t *node, char *buf, size_t cap) {
    if (!buf || cap == 0) return;
    if (!node || node == g_vfs_root || node->parent == node || node->name[0] == '\0') {
        strlcpy(buf, "/", cap);
        return;
    }
    const char *segs[32];
    int n = 0;
    vfs_node_t *cur = node;
    while (cur && cur != g_vfs_root && cur->parent != cur && cur->name[0] != '\0' && n < 32) {
        segs[n++] = cur->name;
        cur = cur->parent;
    }
    size_t pos = 0;
    for (int i = n - 1; i >= 0 && pos + 2 < cap; i--) {
        buf[pos++] = '/';
        size_t sl = strlen(segs[i]);
        if (pos + sl >= cap) sl = cap - pos - 1;
        memcpy(buf + pos, segs[i], sl);
        pos += sl;
    }
    if (pos == 0) buf[pos++] = '/';
    buf[pos] = '\0';
}

static int resolve_dirfd_base(process_t *proc, int dirfd, const char *path,
                              char *dirfd_buf, size_t cap, const char **out_base) {
    const char *base = proc ? proc->cwd : "/";
    if (path && path[0] != '/' && dirfd != AT_FDCWD) {
        file_desc_t *dfd = proc_get_fd(proc, dirfd);
        if (!dfd || !dfd->vnode || !S_ISDIR(dfd->vnode->mode)) {
            return -ENOTDIR;
        }
        vfs_node_build_path(dfd->vnode, dirfd_buf, cap);
        base = dirfd_buf;
    }
    *out_base = base;
    return 0;
}

int vfs_unlink_at(process_t *proc, int dirfd, const char *path, int flags) {
    if (!path || path[0] == '\0') return -ENOENT;
    char dbuf[VFS_PATH_MAX];
    const char *base = "/";
    int rc = resolve_dirfd_base(proc, dirfd, path, dbuf, sizeof(dbuf), &base);
    if (rc < 0) return rc;

    vfs_node_t *target = NULL;
    rc = vfs_resolve(base, path, false, &target);
    if (rc < 0) return rc;
    if (target == g_vfs_root) return -EBUSY;

    if (flags & AT_REMOVEDIR) {
        if (!S_ISDIR(target->mode)) return -ENOTDIR;
        if (!list_empty(&target->children)) return -ENOTEMPTY;
    } else {
        if (S_ISDIR(target->mode)) return -EISDIR;
    }

    vfs_node_t *parent = NULL;
    char leaf[VFS_NAME_MAX + 1];
    rc = split_parent_and_base(base, path, &parent, leaf);
    if (rc < 0) return rc;
    if (!parent || !parent->ops || !parent->ops->unlink) return -EROFS;
    return parent->ops->unlink(parent, leaf);
}

int vfs_symlink_at(process_t *proc, const char *target, int newdirfd, const char *linkpath) {
    if (!target || !linkpath || linkpath[0] == '\0') return -EINVAL;
    char dbuf[VFS_PATH_MAX];
    const char *base = "/";
    int rc = resolve_dirfd_base(proc, newdirfd, linkpath, dbuf, sizeof(dbuf), &base);
    if (rc < 0) return rc;

    vfs_node_t *existing = NULL;
    if (vfs_resolve(base, linkpath, false, &existing) == 0) return -EEXIST;

    vfs_node_t *parent = NULL;
    char leaf[VFS_NAME_MAX + 1];
    rc = split_parent_and_base(base, linkpath, &parent, leaf);
    if (rc < 0) return rc;
    if (!parent || !parent->ops || !parent->ops->symlink) return -EROFS;
    return parent->ops->symlink(parent, leaf, target);
}

int vfs_link_at(process_t *proc, int olddirfd, const char *oldpath,
                int newdirfd, const char *newpath, int flags) {
    if (!oldpath || !newpath) return -EINVAL;
    char obuf[VFS_PATH_MAX], nbuf[VFS_PATH_MAX];
    const char *obase = "/", *nbase = "/";
    int rc = resolve_dirfd_base(proc, olddirfd, oldpath, obuf, sizeof(obuf), &obase);
    if (rc < 0) return rc;
    rc = resolve_dirfd_base(proc, newdirfd, newpath, nbuf, sizeof(nbuf), &nbase);
    if (rc < 0) return rc;

    vfs_node_t *src = NULL;
    rc = vfs_resolve(obase, oldpath, (flags & 0x400 /* AT_SYMLINK_FOLLOW */) != 0, &src);
    if (rc < 0) return rc;
    if (S_ISDIR(src->mode)) return -EPERM;

    vfs_node_t *existing = NULL;
    if (vfs_resolve(nbase, newpath, false, &existing) == 0) return -EEXIST;

    vfs_node_t *dst_parent = NULL;
    char leaf[VFS_NAME_MAX + 1];
    rc = split_parent_and_base(nbase, newpath, &dst_parent, leaf);
    if (rc < 0) return rc;
    if (!dst_parent || !dst_parent->ops || !dst_parent->ops->create) return -EROFS;

    vfs_node_t *dst = NULL;
    rc = dst_parent->ops->create(dst_parent, leaf, src->mode, &dst);
    if (rc < 0) return rc;

    /* Share backing ramfs storage or copy contents across filesystems */
    if (src->ops == &g_ramfs_ops && dst->ops == &g_ramfs_ops) {
        dst->fs_private = src->fs_private;
        dst->size = src->size;
        dst->ino = src->ino;
    } else if (src->size > 0 && src->ops && src->ops->read && dst->ops && dst->ops->write) {
        uint8_t *tmp = kmalloc(4096);
        if (tmp) {
            uint64_t off = 0;
            while (off < src->size) {
                ssize_t r = src->ops->read(src, tmp, 4096, off, 0);
                if (r <= 0) break;
                dst->ops->write(dst, tmp, (size_t)r, off, 0);
                off += (uint64_t)r;
            }
            kfree(tmp);
        }
    }
    return 0;
}

int vfs_rename_at(process_t *proc, int olddirfd, const char *oldpath,
                  int newdirfd, const char *newpath, unsigned int rflags) {
    if (!oldpath || !newpath) return -EINVAL;
    char obuf[VFS_PATH_MAX], nbuf[VFS_PATH_MAX];
    const char *obase = "/", *nbase = "/";
    int rc = resolve_dirfd_base(proc, olddirfd, oldpath, obuf, sizeof(obuf), &obase);
    if (rc < 0) return rc;
    rc = resolve_dirfd_base(proc, newdirfd, newpath, nbuf, sizeof(nbuf), &nbase);
    if (rc < 0) return rc;

    vfs_node_t *src = NULL;
    rc = vfs_resolve(obase, oldpath, false, &src);
    if (rc < 0) return rc;

    vfs_node_t *dst_exist = NULL;
    bool has_dst = (vfs_resolve(nbase, newpath, false, &dst_exist) == 0);
    if (has_dst && (rflags & 1U /* RENAME_NOREPLACE */)) return -EEXIST;
    if (!has_dst && (rflags & 2U /* RENAME_EXCHANGE */)) return -ENOENT;
    if (src == dst_exist) return 0;

    vfs_node_t *old_parent = NULL, *new_parent = NULL;
    char old_leaf[VFS_NAME_MAX + 1], new_leaf[VFS_NAME_MAX + 1];
    if (split_parent_and_base(obase, oldpath, &old_parent, old_leaf) < 0) return -ENOENT;
    if (split_parent_and_base(nbase, newpath, &new_parent, new_leaf) < 0) return -ENOENT;

    if (rflags & 2U /* RENAME_EXCHANGE */) {
        char tmp_name[VFS_NAME_MAX + 1];
        strlcpy(tmp_name, src->name, sizeof(tmp_name));
        strlcpy(src->name, dst_exist->name, sizeof(src->name));
        strlcpy(dst_exist->name, tmp_name, sizeof(dst_exist->name));
        return 0;
    }

    if (has_dst && new_parent->ops && new_parent->ops->unlink) {
        new_parent->ops->unlink(new_parent, new_leaf);
    }

    /* Fast atomic in-tree move for ramfs / tmpfs */
    if (src->ops == &g_ramfs_ops && new_parent->ops == &g_ramfs_ops) {
        uint64_t irq1 = spin_lock_irqsave(&old_parent->lock);
        list_del(&src->sibling);
        spin_unlock_irqrestore(&old_parent->lock, irq1);

        strlcpy(src->name, new_leaf, sizeof(src->name));
        src->parent = new_parent;

        uint64_t irq2 = spin_lock_irqsave(&new_parent->lock);
        list_add_tail(&src->sibling, &new_parent->children);
        spin_unlock_irqrestore(&new_parent->lock, irq2);
        return 0;
    }

    /* Cross-FS / block-FS fallback: copy + unlink */
    rc = vfs_link_at(proc, olddirfd, oldpath, newdirfd, newpath, 0);
    if (rc == 0 && old_parent->ops && old_parent->ops->unlink) {
        old_parent->ops->unlink(old_parent, old_leaf);
    }
    return rc;
}

int vfs_mknod_at(process_t *proc, int dirfd, const char *path, mode_t mode, dev_t dev) {
    if (!path) return -EINVAL;
    char dbuf[VFS_PATH_MAX];
    const char *base = "/";
    int rc = resolve_dirfd_base(proc, dirfd, path, dbuf, sizeof(dbuf), &base);
    if (rc < 0) return rc;

    vfs_node_t *existing = NULL;
    if (vfs_resolve(base, path, false, &existing) == 0) return -EEXIST;

    vfs_node_t *parent = NULL;
    char leaf[VFS_NAME_MAX + 1];
    rc = split_parent_and_base(base, path, &parent, leaf);
    if (rc < 0) return rc;
    if (!parent || parent->ops != &g_ramfs_ops) return -EROFS;

    mode_t ftype = mode & S_IFMT;
    if (ftype == 0) ftype = S_IFREG;
    vfs_node_t *n = NULL;
    rc = ramfs_create_child(parent, leaf, (mode & 07777U) | ftype, &n);
    if (rc == 0 && n) n->rdev = dev;
    return rc;
}

int vfs_umount_path(process_t *proc, const char *path) {
    if (!path) return -EINVAL;
    vfs_node_t *parent = NULL;
    char leaf[VFS_NAME_MAX + 1];
    int rc = split_parent_and_base(proc ? proc->cwd : "/", path, &parent, leaf);
    if (rc < 0 || !parent) return rc;
    uint64_t irq = spin_lock_irqsave(&parent->lock);
    vfs_node_t *child;
    list_for_each_entry(child, &parent->children, sibling) {
        if (strcmp(child->name, leaf) == 0 && child->mounted_root) {
            child->mounted_root = NULL;
            spin_unlock_irqrestore(&parent->lock, irq);
            return 0;
        }
    }
    spin_unlock_irqrestore(&parent->lock, irq);
    return -EINVAL;
}

int vfs_open_at(process_t *proc, int dirfd, const char *path,
                uint32_t flags, mode_t mode, file_desc_t **out_fd) {
    if (!path || !out_fd) return -EINVAL;

    char dirfd_path[VFS_PATH_MAX];
    const char *base_cwd = proc ? proc->cwd : "/";
    if (path[0] != '/' && dirfd != AT_FDCWD) {
        file_desc_t *dfd = proc_get_fd(proc, dirfd);
        if (!dfd || !dfd->vnode || !S_ISDIR(dfd->vnode->mode)) {
            return -ENOTDIR;
        }
        vfs_node_build_path(dfd->vnode, dirfd_path, sizeof(dirfd_path));
        base_cwd = dirfd_path;
    }

    if (strcmp(path, "/dev/ptmx") == 0 || strcmp(path, "/dev/pts/ptmx") == 0) {
        return ptmx_allocate_master(out_fd, flags);
    }

    vfs_node_t *node = NULL;
    bool follow = !(flags & O_NOFOLLOW);
    int rc = vfs_resolve(base_cwd, path, follow, &node);

    if (rc == -ENOENT && (flags & O_CREAT)) {
        vfs_node_t *parent = NULL;
        char base[VFS_NAME_MAX + 1];
        rc = split_parent_and_base(base_cwd, path, &parent, base);
        if (rc < 0) return rc;
        if (!parent->ops || !parent->ops->create) return -EROFS;
        rc = parent->ops->create(parent, base, mode & ~(proc ? proc->umask : 0), &node);
        if (rc < 0) return rc;
    } else if (rc < 0) {
        return rc;
    } else if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
        return -EEXIST;
    }

    if ((flags & O_DIRECTORY) && !S_ISDIR(node->mode)) {
        return -ENOTDIR;
    }

    if ((flags & O_TRUNC) && S_ISREG(node->mode) && node->ops && node->ops->truncate) {
        node->ops->truncate(node, 0);
    }

    if (node->ops && node->ops->open) {
        rc = node->ops->open(node, flags);
        if (rc < 0) return rc;
    }

    file_desc_t *fd = kzalloc(sizeof(file_desc_t));
    if (!fd) return -ENOMEM;
    fd->type = FD_TYPE_VNODE;
    fd->flags = flags;
    fd->offset = (flags & O_APPEND) ? node->size : 0;
    fd->vnode = node;
    spinlock_init(&fd->lock);
    fd->refcount = 1;

    *out_fd = fd;
    return 0;
}

ssize_t vfs_read_fd(file_desc_t *fd, void *buf, size_t count) {
    if (!fd) return -EBADF;
    if (!fd->vnode || !fd->vnode->ops || !fd->vnode->ops->read) return -EINVAL;

    ssize_t n = fd->vnode->ops->read(fd->vnode, buf, count, fd->offset, fd->flags);
    if (n > 0 && S_ISREG(fd->vnode->mode)) {
        fd->offset += (uint64_t)n;
    }
    return n;
}

ssize_t vfs_write_fd(file_desc_t *fd, const void *buf, size_t count) {
    if (!fd) return -EBADF;
    if (!fd->vnode || !fd->vnode->ops || !fd->vnode->ops->write) return -EINVAL;

    if (fd->flags & O_APPEND) {
        fd->offset = fd->vnode->size;
    }
    ssize_t n = fd->vnode->ops->write(fd->vnode, buf, count, fd->offset, fd->flags);
    if (n > 0 && S_ISREG(fd->vnode->mode)) {
        fd->offset += (uint64_t)n;
    }
    return n;
}

off_t vfs_lseek_fd(file_desc_t *fd, off_t offset, int whence) {
    if (!fd || !fd->vnode) return -EBADF;
    if (S_ISFIFO(fd->vnode->mode) || S_ISSOCK(fd->vnode->mode)) return -ESPIPE;

    int64_t next = 0;
    if (whence == SEEK_SET)      next = offset;
    else if (whence == SEEK_CUR) next = (int64_t)fd->offset + offset;
    else if (whence == SEEK_END) next = (int64_t)fd->vnode->size + offset;
    else return -EINVAL;

    if (next < 0) return -EINVAL;
    fd->offset = (uint64_t)next;
    return next;
}

int vfs_stat_node(vfs_node_t *node, struct linux_stat *st) {
    if (!node || !st) return -EINVAL;
    memset(st, 0, sizeof(*st));
    st->st_dev     = 1;
    st->st_ino     = node->ino;
    st->st_nlink   = S_ISDIR(node->mode) ? 2 : 1;
    st->st_mode    = node->mode;
    st->st_uid     = node->uid;
    st->st_gid     = node->gid;
    st->st_rdev    = node->rdev;
    st->st_size    = (int64_t)node->size;
    st->st_blksize = 4096;
    st->st_blocks  = (int64_t)ALIGN_UP(node->size, 512) / 512;
    st->st_atime_sec = node->mtime;
    st->st_mtime_sec = node->mtime;
    st->st_ctime_sec = node->mtime;
    return 0;
}

file_desc_t *vfs_dup_fd(file_desc_t *fd) {
    if (!fd) return NULL;
    __atomic_add_fetch(&fd->refcount, 1, __ATOMIC_SEQ_CST);
    return fd;
}

void vfs_close_fd(file_desc_t *fd) {
    if (!fd) return;
    if (__atomic_sub_fetch(&fd->refcount, 1, __ATOMIC_SEQ_CST) != 0) {
        return;
    }
    if (fd->type == FD_TYPE_VNODE && fd->vnode && fd->vnode->ops && fd->vnode->ops->close) {
        fd->vnode->ops->close(fd->vnode);
    }
    kfree(fd);
}

int proc_alloc_fd(process_t *proc, file_desc_t *fdesc, int min_fd, uint32_t fd_flags) {
    if (!proc || !fdesc || min_fd < 0 || min_fd >= MAX_FD_PER_PROC) return -EMFILE;
    uint64_t irq = spin_lock_irqsave(&proc->fd_lock);
    for (int i = min_fd; i < MAX_FD_PER_PROC; i++) {
        if (proc->fds[i] == NULL) {
            proc->fds[i] = fdesc;
            proc->fd_flags[i] = fd_flags;
            spin_unlock_irqrestore(&proc->fd_lock, irq);
            return i;
        }
    }
    spin_unlock_irqrestore(&proc->fd_lock, irq);
    return -EMFILE;
}

file_desc_t *proc_get_fd(process_t *proc, int fd) {
    if (!proc || fd < 0 || fd >= MAX_FD_PER_PROC) return NULL;
    uint64_t irq = spin_lock_irqsave(&proc->fd_lock);
    file_desc_t *f = proc->fds[fd];
    spin_unlock_irqrestore(&proc->fd_lock, irq);
    return f;
}

int proc_close_fd(process_t *proc, int fd) {
    if (!proc || fd < 0 || fd >= MAX_FD_PER_PROC) return -EBADF;
    uint64_t irq = spin_lock_irqsave(&proc->fd_lock);
    file_desc_t *f = proc->fds[fd];
    proc->fds[fd] = NULL;
    proc->fd_flags[fd] = 0;
    spin_unlock_irqrestore(&proc->fd_lock, irq);
    if (!f) return -EBADF;
    vfs_close_fd(f);
    return 0;
}

/* ==========================================================================
 * USTAR Tar Initramfs Extractor (from Limine boot modules)
 * ========================================================================== */

struct ustar_hdr {
    char name[100];
    char mode[8];
    char uid[8];
    char gid[8];
    char size[12];
    char mtime[12];
    char chksum[8];
    char typeflag;
    char linkname[100];
    char magic[6];
    char version[2];
    char uname[32];
    char gname[32];
    char devmajor[8];
    char devminor[8];
    char prefix[155];
    char pad[12];
};

static uint64_t oct2u64(const char *s, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n && s[i]; i++) {
        if (s[i] >= '0' && s[i] <= '7') {
            v = (v << 3) + (uint64_t)(s[i] - '0');
        }
    }
    return v;
}

int ustar_extract_to_vfs(const void *archive, size_t size) {
    if (!archive || size < 512) return -EINVAL;
    const uint8_t *ptr = archive;
    size_t off = 0;
    int files = 0;

    while (off + 512 <= size) {
        const struct ustar_hdr *h = (const struct ustar_hdr *)(ptr + off);
        if (h->name[0] == '\0') break;
        if (memcmp(h->magic, "ustar", 5) != 0) {
            return -EINVAL;
        }

        uint64_t fsz = oct2u64(h->size, sizeof(h->size));
        mode_t mode  = (mode_t)oct2u64(h->mode, sizeof(h->mode));

        char full[VFS_PATH_MAX];
        if (h->prefix[0]) {
            snprintf(full, sizeof(full), "/%s/%s", h->prefix, h->name);
        } else if (h->name[0] == '/') {
            strlcpy(full, h->name, sizeof(full));
        } else {
            snprintf(full, sizeof(full), "/%s", h->name);
        }

        if (h->typeflag == '5') {
            vfs_mkdir_p(full, mode ? mode : 0755);
        } else if (h->typeflag == '2') {
            char linkbuf[104];
            size_t lln = 0;
            while (lln < sizeof(h->linkname) && h->linkname[lln]) lln++;
            memcpy(linkbuf, h->linkname, lln);
            linkbuf[lln] = '\0';
            vfs_node_t *parent = NULL;
            char base[VFS_NAME_MAX + 1];
            if (split_parent_and_base("/", full, &parent, base) == 0 && parent && parent->ops->symlink) {
                parent->ops->symlink(parent, base, linkbuf);
            }
        } else if (h->typeflag == '0' || h->typeflag == '\0') {
            if (off + 512 + fsz <= size) {
                ramfs_add_file_bytes(full, ptr + off + 512, (size_t)fsz, mode ? mode : 0755);
                files++;
            }
        }

        off += 512 + ALIGN_UP((size_t)fsz, 512);
    }

    klog(KLOG_INFO, "initramfs", "Extracted %d files from USTAR archive into VFS", files);
    return files;
}
