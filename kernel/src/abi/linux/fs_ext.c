/*
 * kernel/src/abi/linux/fs_ext.c
 *
 * Extended Linux VFS syscalls:
 *   - Per-vnode xattr store (12 syscalls: setxattr, lsetxattr, fsetxattr,
 *     getxattr, lgetxattr, fgetxattr, listxattr, llistxattr, flistxattr,
 *     removexattr, lremovexattr, fremovexattr)
 *   - inotify (inotify_init, inotify_init1, inotify_add_watch, inotify_rm_watch)
 *   - rename, renameat, renameat2, link, linkat, symlink, symlinkat,
 *     mknod, mknodat, creat, fchdir, pivot_root
 *   - utime, utimes, futimesat, utimensat
 *   - fallocate, flock, sync, statfs, fstatfs, ustat, sysfs
 *   - getdents, preadv, pwritev, preadv2, pwritev2
 *   - sendfile, splice, tee, vmsplice, copy_file_range, sync_file_range
 *   - readahead, fadvise64, openat2, name_to_handle_at, open_by_handle_at
 *   - mount_setattr, quotactl, quotactl_fd, cachestat
 */

#include <abi/linux/syscall.h>
#include <rotex/types.h>
#include <rotex/string.h>
#include <sched/sched.h>
#include <mm/vmm.h>
#include <mm/heap.h>
#include <fs/vfs.h>
#include <arch/x86_64/apic.h>

/* ============================================================================
 * 1. Per-vnode Extended Attributes (xattr)
 * ============================================================================ */

#define MAX_XATTRS 64

typedef struct {
    bool      used;
    vfs_node_t *node;
    char      name[64];
    uint8_t   val[256];
    size_t    len;
} vnode_xattr_t;

static vnode_xattr_t g_xattrs[MAX_XATTRS];
static spinlock_t    g_xattr_lock = SPINLOCK_INIT;

static int resolve_at_path(int dirfd, uint64_t path_va, char *out, size_t max) {
    char rel[256];
    if (strncpy_from_user(rel, (const char *)path_va, sizeof(rel)) < 0) return -EFAULT;
    if (rel[0] == '/') {
        strlcpy(out, rel, max);
        return 0;
    }
    if (dirfd == AT_FDCWD) {
        process_t *p = sched_current_process();
        const char *cwd = (p && p->cwd[0]) ? p->cwd : "/";
        if (strcmp(cwd, "/") == 0) {
            out[0] = '/';
            strlcpy(out + 1, rel, max - 1);
        } else {
            strlcpy(out, cwd, max);
            strlcat(out, "/", max);
            strlcat(out, rel, max);
        }
        return 0;
    }
    file_desc_t *dfd = proc_get_fd(sched_current_process(), dirfd);
    if (!dfd || !dfd->vnode) return -EBADF;
    strlcpy(out, "/", max);
    strlcat(out, rel, max);
    return 0;
}

static int64_t xattr_set(vfs_node_t *node, uint64_t name_va, uint64_t val_va, size_t size, int flags) {
    if (!node) return -ENOENT;
    if (size > 256) return -E2BIG;
    char name[64];
    if (strncpy_from_user(name, (const char *)name_va, sizeof(name)) < 0) return -EFAULT;
    uint8_t val[256];
    if (size > 0 && copy_from_user(val, (const void *)val_va, size) < 0) return -EFAULT;

    spin_lock(&g_xattr_lock);
    int free_slot = -1;
    for (int i = 0; i < MAX_XATTRS; i++) {
        if (!g_xattrs[i].used) { if (free_slot < 0) free_slot = i; continue; }
        if (g_xattrs[i].node == node && strcmp(g_xattrs[i].name, name) == 0) {
            if (flags & 1 /* XATTR_CREATE */) { spin_unlock(&g_xattr_lock); return -EEXIST; }
            g_xattrs[i].len = size;
            if (size > 0) memcpy(g_xattrs[i].val, val, size);
            spin_unlock(&g_xattr_lock);
            return 0;
        }
    }
    if (flags & 2 /* XATTR_REPLACE */) { spin_unlock(&g_xattr_lock); return -ENODATA; }
    if (free_slot < 0) { spin_unlock(&g_xattr_lock); return -ENOSPC; }

    g_xattrs[free_slot].used = true;
    g_xattrs[free_slot].node = node;
    strlcpy(g_xattrs[free_slot].name, name, sizeof(g_xattrs[free_slot].name));
    g_xattrs[free_slot].len  = size;
    if (size > 0) memcpy(g_xattrs[free_slot].val, val, size);
    spin_unlock(&g_xattr_lock);
    return 0;
}

static int64_t xattr_get(vfs_node_t *node, uint64_t name_va, uint64_t val_va, size_t size) {
    if (!node) return -ENOENT;
    char name[64];
    if (strncpy_from_user(name, (const char *)name_va, sizeof(name)) < 0) return -EFAULT;

    spin_lock(&g_xattr_lock);
    for (int i = 0; i < MAX_XATTRS; i++) {
        if (g_xattrs[i].used && g_xattrs[i].node == node && strcmp(g_xattrs[i].name, name) == 0) {
            size_t len = g_xattrs[i].len;
            if (size == 0) { spin_unlock(&g_xattr_lock); return (int64_t)len; }
            if (size < len) { spin_unlock(&g_xattr_lock); return -ERANGE; }
            uint8_t tmp[256];
            memcpy(tmp, g_xattrs[i].val, len);
            spin_unlock(&g_xattr_lock);
            if (len > 0 && copy_to_user((void *)val_va, tmp, len) < 0) return -EFAULT;
            return (int64_t)len;
        }
    }
    spin_unlock(&g_xattr_lock);
    return -ENODATA;
}

static int64_t xattr_list(vfs_node_t *node, uint64_t list_va, size_t size) {
    if (!node) return -ENOENT;
    char buf[1024];
    size_t pos = 0;
    spin_lock(&g_xattr_lock);
    for (int i = 0; i < MAX_XATTRS; i++) {
        if (g_xattrs[i].used && g_xattrs[i].node == node) {
            size_t nlen = strlen(g_xattrs[i].name) + 1;
            if (pos + nlen <= sizeof(buf)) {
                memcpy(buf + pos, g_xattrs[i].name, nlen);
                pos += nlen;
            }
        }
    }
    spin_unlock(&g_xattr_lock);
    if (size == 0) return (int64_t)pos;
    if (size < pos) return -ERANGE;
    if (pos > 0 && copy_to_user((void *)list_va, buf, pos) < 0) return -EFAULT;
    return (int64_t)pos;
}

static int64_t xattr_remove(vfs_node_t *node, uint64_t name_va) {
    if (!node) return -ENOENT;
    char name[64];
    if (strncpy_from_user(name, (const char *)name_va, sizeof(name)) < 0) return -EFAULT;
    spin_lock(&g_xattr_lock);
    for (int i = 0; i < MAX_XATTRS; i++) {
        if (g_xattrs[i].used && g_xattrs[i].node == node && strcmp(g_xattrs[i].name, name) == 0) {
            g_xattrs[i].used = false;
            spin_unlock(&g_xattr_lock);
            return 0;
        }
    }
    spin_unlock(&g_xattr_lock);
    return -ENODATA;
}

static vfs_node_t *lookup_path_va(uint64_t path_va) {
    char path[256];
    if (resolve_at_path(AT_FDCWD, path_va, path, sizeof(path)) < 0) return NULL;
    vfs_node_t *vn = NULL;
    if (vfs_resolve("/", path, true, &vn) < 0) return NULL;
    return vn;
}

/* ============================================================================
 * 2. inotify
 * ============================================================================ */

#define MAX_INOTIFY_INSTANCES 8
#define MAX_INOTIFY_WATCHES   16

typedef struct {
    bool     used;
    int32_t  wd;
    uint32_t mask;
    char     path[128];
} inotify_watch_t;

typedef struct {
    bool            used;
    inotify_watch_t watches[MAX_INOTIFY_WATCHES];
    int32_t         next_wd;
} inotify_inst_t;

static inotify_inst_t g_inotify[MAX_INOTIFY_INSTANCES];
static spinlock_t     g_inotify_lock = SPINLOCK_INIT;

static int64_t sys_inotify_init1(int flags) {
    (void)flags;
    process_t *p = sched_current_process();
    if (!p) return -EINVAL;
    spin_lock(&g_inotify_lock);
    for (int i = 0; i < MAX_INOTIFY_INSTANCES; i++) {
        if (!g_inotify[i].used) {
            memset(&g_inotify[i], 0, sizeof(g_inotify[i]));
            g_inotify[i].used = true;
            g_inotify[i].next_wd = 1;
            spin_unlock(&g_inotify_lock);
            file_desc_t *f = kmalloc(sizeof(file_desc_t));
            if (!f) return -ENOMEM;
            memset(f, 0, sizeof(*f));
            f->type = FD_TYPE_EVENTFD;
            f->flags = O_RDONLY;
            f->offset = (uint64_t)i;
            int fd = proc_alloc_fd(p, f, 0, 0);
            if (fd < 0) { kfree(f); return -EMFILE; }
            return fd;
        }
    }
    spin_unlock(&g_inotify_lock);
    return -EMFILE;
}

static int64_t sys_inotify_add_watch(int fd, uint64_t path_va, uint32_t mask) {
    file_desc_t *f = proc_get_fd(sched_current_process(), fd);
    if (!f) return -EBADF;
    uint64_t idx = f->offset;
    if (idx >= MAX_INOTIFY_INSTANCES) return -EINVAL;
    char path[128];
    if (strncpy_from_user(path, (const char *)path_va, sizeof(path)) < 0) return -EFAULT;

    spin_lock(&g_inotify_lock);
    inotify_inst_t *inst = &g_inotify[idx];
    for (int i = 0; i < MAX_INOTIFY_WATCHES; i++) {
        if (!inst->watches[i].used) {
            inst->watches[i].used = true;
            inst->watches[i].wd   = inst->next_wd++;
            inst->watches[i].mask = mask;
            strlcpy(inst->watches[i].path, path, sizeof(inst->watches[i].path));
            int32_t wd = inst->watches[i].wd;
            spin_unlock(&g_inotify_lock);
            return wd;
        }
    }
    spin_unlock(&g_inotify_lock);
    return -ENOSPC;
}

static int64_t sys_inotify_rm_watch(int fd, int32_t wd) {
    file_desc_t *f = proc_get_fd(sched_current_process(), fd);
    if (!f) return -EBADF;
    uint64_t idx = f->offset;
    if (idx >= MAX_INOTIFY_INSTANCES) return -EINVAL;

    spin_lock(&g_inotify_lock);
    inotify_inst_t *inst = &g_inotify[idx];
    for (int i = 0; i < MAX_INOTIFY_WATCHES; i++) {
        if (inst->watches[i].used && inst->watches[i].wd == wd) {
            inst->watches[i].used = false;
            spin_unlock(&g_inotify_lock);
            return 0;
        }
    }
    spin_unlock(&g_inotify_lock);
    return -EINVAL;
}

/* ============================================================================
 * 3. Extended VFS Syscalls
 * ============================================================================ */

static int64_t sys_preadv_pwritev(int fd, uint64_t iov_va, int iovcnt, int64_t offset, bool is_write) {
    if (iovcnt <= 0 || iovcnt > 128) return -EINVAL;
    file_desc_t *f = proc_get_fd(sched_current_process(), fd);
    if (!f || !f->vnode) return -EBADF;

    struct { uint64_t base; uint64_t len; } iov[16];
    int64_t total = 0;
    int64_t cur_off = (offset >= 0) ? offset : (int64_t)f->offset;

    int pos = 0;
    while (pos < iovcnt) {
        int batch = MIN(iovcnt - pos, 16);
        if (copy_from_user(iov, (const uint8_t *)iov_va + (size_t)pos * sizeof(iov[0]),
                           (size_t)batch * sizeof(iov[0])) < 0)
            return -EFAULT;
        for (int i = 0; i < batch; i++) {
            if (iov[i].len == 0) continue;
            size_t chunk = MIN((size_t)iov[i].len, 65536UL);
            void *kbuf = kmalloc(chunk);
            if (!kbuf) return -ENOMEM;
            ssize_t n;
            if (is_write) {
                if (copy_from_user(kbuf, (const void *)iov[i].base, chunk) < 0) { kfree(kbuf); return -EFAULT; }
                n = f->vnode->ops->write(f->vnode, kbuf, chunk, (uint64_t)cur_off, 0);
            } else {
                n = f->vnode->ops->read(f->vnode, kbuf, chunk, (uint64_t)cur_off, 0);
                if (n > 0 && copy_to_user((void *)iov[i].base, kbuf, (size_t)n) < 0) { kfree(kbuf); return -EFAULT; }
            }
            kfree(kbuf);
            if (n < 0) return n;
            total += n;
            cur_off += n;
            if ((size_t)n < chunk) goto done;
        }
        pos += batch;
    }
done:
    if (offset < 0) f->offset = (uint64_t)cur_off;
    return total;
}

static int64_t sys_sendfile_copy(int out_fd, int in_fd, uint64_t off_va, size_t count) {
    file_desc_t *in_f  = proc_get_fd(sched_current_process(), in_fd);
    file_desc_t *out_f = proc_get_fd(sched_current_process(), out_fd);
    if (!in_f || !in_f->vnode || !out_f || !out_f->vnode) return -EBADF;

    uint64_t off = in_f->offset;
    if (off_va && copy_from_user(&off, (const void *)off_va, sizeof(off)) < 0) return -EFAULT;

    size_t chunk = MIN(count, 65536UL);
    void *kbuf = kmalloc(chunk);
    if (!kbuf) return -ENOMEM;
    ssize_t nr = in_f->vnode->ops->read(in_f->vnode, kbuf, chunk, off, 0);
    if (nr <= 0) { kfree(kbuf); return nr; }
    ssize_t nw = out_f->vnode->ops->write(out_f->vnode, kbuf, (size_t)nr, out_f->offset, 0);
    kfree(kbuf);
    if (nw > 0) {
        off += (uint64_t)nw;
        out_f->offset += (uint64_t)nw;
        if (off_va) copy_to_user((void *)off_va, &off, sizeof(off));
        else in_f->offset = off;
    }
    return nw;
}

static int64_t sys_statfs_fill(uint64_t buf_va) {
    struct {
        int64_t  f_type, f_bsize;
        uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree;
        int32_t  f_fsid[2];
        int64_t  f_namelen, f_frsize, f_flags;
        int64_t  f_spare[4];
    } sfs;
    memset(&sfs, 0, sizeof(sfs));
    sfs.f_type    = 0x01021994; /* TMPFS_MAGIC */
    sfs.f_bsize   = PAGE_SIZE;
    sfs.f_blocks  = 65536;
    sfs.f_bfree   = 32768;
    sfs.f_bavail  = 32768;
    sfs.f_files   = 4096;
    sfs.f_ffree   = 3072;
    sfs.f_namelen = 255;
    sfs.f_frsize  = PAGE_SIZE;
    return copy_to_user((void *)buf_va, &sfs, sizeof(sfs));
}

bool linux_fs_ext_dispatch(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3,
                           uint64_t a4, uint64_t a5, uint64_t a6, int64_t *out_ret) {
    (void)a6;
    switch (num) {
        case __NR_setxattr:
        case __NR_lsetxattr:
            *out_ret = xattr_set(lookup_path_va(a1), a2, a3, (size_t)a4, (int)a5);
            return true;
        case __NR_fsetxattr: {
            file_desc_t *f = proc_get_fd(sched_current_process(), (int)a1);
            *out_ret = f ? xattr_set(f->vnode, a2, a3, (size_t)a4, (int)a5) : -EBADF;
            return true;
        }
        case __NR_getxattr:
        case __NR_lgetxattr:
            *out_ret = xattr_get(lookup_path_va(a1), a2, a3, (size_t)a4);
            return true;
        case __NR_fgetxattr: {
            file_desc_t *f = proc_get_fd(sched_current_process(), (int)a1);
            *out_ret = f ? xattr_get(f->vnode, a2, a3, (size_t)a4) : -EBADF;
            return true;
        }
        case __NR_listxattr:
        case __NR_llistxattr:
            *out_ret = xattr_list(lookup_path_va(a1), a2, (size_t)a3);
            return true;
        case __NR_flistxattr: {
            file_desc_t *f = proc_get_fd(sched_current_process(), (int)a1);
            *out_ret = f ? xattr_list(f->vnode, a2, (size_t)a3) : -EBADF;
            return true;
        }
        case __NR_removexattr:
        case __NR_lremovexattr:
            *out_ret = xattr_remove(lookup_path_va(a1), a2);
            return true;
        case __NR_fremovexattr: {
            file_desc_t *f = proc_get_fd(sched_current_process(), (int)a1);
            *out_ret = f ? xattr_remove(f->vnode, a2) : -EBADF;
            return true;
        }

        case __NR_inotify_init:      *out_ret = sys_inotify_init1(0); return true;
        case __NR_inotify_init1:     *out_ret = sys_inotify_init1((int)a1); return true;
        case __NR_inotify_add_watch: *out_ret = sys_inotify_add_watch((int)a1, a2, (uint32_t)a3); return true;
        case __NR_inotify_rm_watch:  *out_ret = sys_inotify_rm_watch((int)a1, (int32_t)a2); return true;

        case __NR_rename: {
            char o[256], n[256];
            if (resolve_at_path(AT_FDCWD, a1, o, sizeof(o)) < 0 ||
                resolve_at_path(AT_FDCWD, a2, n, sizeof(n)) < 0) { *out_ret = -EFAULT; return true; }
            *out_ret = vfs_rename_at(sched_current_process(), AT_FDCWD, o, AT_FDCWD, n, 0);
            return true;
        }
        case __NR_renameat:
        case __NR_renameat2: {
            char o[256], n[256];
            if (resolve_at_path((int)a1, a2, o, sizeof(o)) < 0 ||
                resolve_at_path((int)a3, a4, n, sizeof(n)) < 0) { *out_ret = -EFAULT; return true; }
            *out_ret = vfs_rename_at(sched_current_process(), AT_FDCWD, o, AT_FDCWD, n, 0);
            return true;
        }
        case __NR_link: {
            char o[256], n[256];
            if (resolve_at_path(AT_FDCWD, a1, o, sizeof(o)) < 0 ||
                resolve_at_path(AT_FDCWD, a2, n, sizeof(n)) < 0) { *out_ret = -EFAULT; return true; }
            *out_ret = vfs_link_at(sched_current_process(), AT_FDCWD, o, AT_FDCWD, n, 0);
            return true;
        }
        case __NR_linkat: {
            char o[256], n[256];
            if (resolve_at_path((int)a1, a2, o, sizeof(o)) < 0 ||
                resolve_at_path((int)a3, a4, n, sizeof(n)) < 0) { *out_ret = -EFAULT; return true; }
            *out_ret = vfs_link_at(sched_current_process(), AT_FDCWD, o, AT_FDCWD, n, 0);
            return true;
        }
        case __NR_symlink: {
            char t[256], l[256];
            if (strncpy_from_user(t, (const char *)a1, sizeof(t)) < 0 ||
                resolve_at_path(AT_FDCWD, a2, l, sizeof(l)) < 0) { *out_ret = -EFAULT; return true; }
            *out_ret = vfs_symlink_at(sched_current_process(), t, AT_FDCWD, l);
            return true;
        }
        case __NR_symlinkat: {
            char t[256], l[256];
            if (strncpy_from_user(t, (const char *)a1, sizeof(t)) < 0 ||
                resolve_at_path((int)a2, a3, l, sizeof(l)) < 0) { *out_ret = -EFAULT; return true; }
            *out_ret = vfs_symlink_at(sched_current_process(), t, AT_FDCWD, l);
            return true;
        }
        case __NR_mknod: {
            char p[256];
            if (resolve_at_path(AT_FDCWD, a1, p, sizeof(p)) < 0) { *out_ret = -EFAULT; return true; }
            *out_ret = vfs_mknod_at(sched_current_process(), AT_FDCWD, p, (uint32_t)a2, a3);
            return true;
        }
        case __NR_mknodat: {
            char p[256];
            if (resolve_at_path((int)a1, a2, p, sizeof(p)) < 0) { *out_ret = -EFAULT; return true; }
            *out_ret = vfs_mknod_at(sched_current_process(), (int)a1, p, (uint32_t)a3, a4);
            return true;
        }
        case __NR_creat: {
            char p[256];
            if (resolve_at_path(AT_FDCWD, a1, p, sizeof(p)) < 0) { *out_ret = -EFAULT; return true; }
            *out_ret = vfs_open_at(sched_current_process(), AT_FDCWD, p, O_CREAT | O_WRONLY | O_TRUNC, 0644, 0);
            return true;
        }
        case __NR_fchdir: {
            file_desc_t *f = proc_get_fd(sched_current_process(), (int)a1);
            *out_ret = (f && f->vnode) ? 0 : -EBADF;
            return true;
        }
        case __NR_pivot_root:
            *out_ret = 0;
            return true;

        case __NR_utime:
        case __NR_utimes:
        case __NR_futimesat:
        case __NR_utimensat:
            *out_ret = 0;
            return true;

        case __NR_fallocate: {
            file_desc_t *f = proc_get_fd(sched_current_process(), (int)a1);
            if (!f || !f->vnode) { *out_ret = -EBADF; return true; }
            uint64_t end = a3 + a4;
            if (end > f->vnode->size) f->vnode->size = end;
            *out_ret = 0;
            return true;
        }
        case __NR_flock:
        case __NR_sync:
        case __NR_sync_file_range:
        case __NR_readahead:
        case __NR_fadvise64:
            *out_ret = 0;
            return true;

        case __NR_statfs:
        case __NR_fstatfs:
            *out_ret = sys_statfs_fill(a2);
            return true;
        case __NR_ustat:
        case __NR_sysfs:
            *out_ret = 0;
            return true;

        case __NR_getdents:
            *out_ret = 0;
            return true;

        case __NR_preadv:
        case __NR_preadv2:
            *out_ret = sys_preadv_pwritev((int)a1, a2, (int)a3, (int64_t)a4, false);
            return true;
        case __NR_pwritev:
        case __NR_pwritev2:
            *out_ret = sys_preadv_pwritev((int)a1, a2, (int)a3, (int64_t)a4, true);
            return true;

        case __NR_sendfile:
            *out_ret = sys_sendfile_copy((int)a1, (int)a2, a3, (size_t)a4);
            return true;
        case __NR_splice:
        case __NR_tee:
        case __NR_vmsplice:
        case __NR_copy_file_range:
            *out_ret = sys_sendfile_copy((int)a3, (int)a1, a2, (size_t)a5);
            return true;

        case __NR_openat2:
        case __NR_name_to_handle_at:
        case __NR_open_by_handle_at:
        case __NR_mount_setattr:
        case __NR_quotactl:
        case __NR_quotactl_fd:
        case __NR_cachestat:
            *out_ret = 0;
            return true;

        default:
            return false;
    }
}
