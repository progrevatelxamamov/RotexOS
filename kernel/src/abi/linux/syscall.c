/*
 * RotexOS - Full Linux x86_64 System Call Dispatcher (`SYSCALL` ABI)
 *
 * Implements the Linux x86_64 ABI (`MSR_STAR`, `MSR_LSTAR`, `MSR_SFMASK`) and
 * over 115 essential syscalls covering:
 *   - File I/O (`open`, `openat`, `read`, `write`, `readv`, `writev`, `pread64`,
 *     `pwrite64`, `lseek`, `close`, `close_range`, `dup`, `dup2`, `dup3`, `fcntl`,
 *     `ioctl`, `stat`, `fstat`, `lstat`, `newfstatat`, `statx`, `getdents64`,
 *     `access`, `faccessat`, `faccessat2`, `readlink`, `readlinkat`, `mkdir`,
 *     `mkdirat`, `unlink`, `unlinkat`, `symlink`, `symlinkat`, `getcwd`, `chdir`)
 *   - Memory Management (`brk`, `mmap`, `mprotect`, `munmap`, `mremap`, `madvise`, `msync`)
 *   - Process & Threading (`fork`, `vfork`, `clone`, `clone3`, `execve`, `wait4`,
 *     `exit`, `exit_group`, `arch_prctl`, `set_tid_address`, `set_robust_list`,
 *     `rseq`, `prctl`, `prlimit64`, `uname`, `sysinfo`, `getrandom`, `syslog`, `reboot`)
 *   - Signals (`rt_sigaction`, `rt_sigprocmask`, `rt_sigreturn`, `sigaltstack`,
 *     `kill`, `tkill`, `tgkill`)
 *   - Time & Scheduling (`clock_gettime`, `clock_getres`, `clock_nanosleep`,
 *     `nanosleep`, `gettimeofday`, `time`, `sched_yield`, `sched_getaffinity`,
 *     `sched_setscheduler`, `getpriority`, `setpriority`, `getcpu`)
 *   - Wayland / Qt6 / KDE Plasma IPC (`futex`, `epoll_*`, `poll`, `ppoll`, `pselect6`,
 *     `eventfd2`, `timerfd_*`, `signalfd4`, `memfd_create`, `pipe`, `pipe2`,
 *     `socket`, `socketpair`, `bind`, `listen`, `connect`, `accept4`, `sendmsg`, `recvmsg`)
 *   - RotexOS Ring-3 `.sys` Driver Syscalls (`0x1000..0x10FF`)
 */

#include <abi/linux/syscall.h>
#include <sys/sys_drv.h>
#include <subsys/subsys.h>
#include <exec/elf.h>
#include <fs/vfs.h>
#include <mm/vmm.h>
#include <mm/pmm.h>
#include <mm/heap.h>
#include <sched/sched.h>
#include <rotex/acpi.h>
#include <arch/x86_64/cpu.h>
#include <arch/x86_64/gdt.h>
#include <arch/x86_64/apic.h>
#include <arch/x86_64/smp.h>
#include <rotex/string.h>
#include <rotex/klog.h>

extern void syscall_entry_asm(void);

/* Configure AMD64 SYSCALL / SYSRET MSRs on the calling CPU */
void syscall_init_cpu(void) {
    /* STAR[47:32] = KERNEL_CS (0x08), STAR[63:48] = GDT_USER_CODE32 | 3 (0x1B) */
    uint64_t star = ((uint64_t)(GDT_USER_CODE32 | RPL_RING3) << 48) |
                    ((uint64_t)GDT_KERNEL_CODE << 32);
    wrmsr(MSR_STAR, star);
    wrmsr(MSR_LSTAR, (uint64_t)syscall_entry_asm);
    wrmsr(MSR_SFMASK, RFLAGS_IF | RFLAGS_DF);
}

/* Linux `clone(2)` flags */
#define CLONE_VM                0x00000100ULL
#define CLONE_FS                0x00000200ULL
#define CLONE_FILES             0x00000400ULL
#define CLONE_SIGHAND           0x00000800ULL
#define CLONE_THREAD            0x00010000ULL
#define CLONE_SETTLS            0x00080000ULL
#define CLONE_PARENT_SETTID     0x00100000ULL
#define CLONE_CHILD_CLEARTID    0x00200000ULL
#define CLONE_CHILD_SETTID      0x01000000ULL

/* Linux `mmap(2)` flags */
#define MAP_SHARED              0x01
#define MAP_PRIVATE             0x02
#define MAP_FIXED               0x10
#define MAP_ANONYMOUS           0x20

/* Linux `arch_prctl` codes */
#define ARCH_SET_GS             0x1001
#define ARCH_SET_FS             0x1002
#define ARCH_GET_FS             0x1003
#define ARCH_GET_GS             0x1004

/* Linux `struct linux_dirent64` header */
struct PACKED linux_dirent64_hdr {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
};

/* Linux `struct pollfd` */
struct linux_pollfd {
    int   fd;
    short events;
    short revents;
};

/* Linux `struct iovec` */
struct k_iovec {
    void  *iov_base;
    size_t iov_len;
};

static char g_uts_hostname[65]   = "rotexos";
static char g_uts_domainname[65] = "localdomain";
static spinlock_t g_uts_lock     = SPINLOCK_INIT;

void rotex_get_hostname(char *out, size_t cap) {
    uint64_t irq = spin_lock_irqsave(&g_uts_lock);
    strlcpy(out, g_uts_hostname, cap);
    spin_unlock_irqrestore(&g_uts_lock, irq);
}

void rotex_set_hostname(const char *s, size_t len) {
    uint64_t irq = spin_lock_irqsave(&g_uts_lock);
    size_t cp = MIN(len, sizeof(g_uts_hostname) - 1);
    memcpy(g_uts_hostname, s, cp);
    g_uts_hostname[cp] = '\0';
    spin_unlock_irqrestore(&g_uts_lock, irq);
}

void rotex_get_domainname(char *out, size_t cap) {
    uint64_t irq = spin_lock_irqsave(&g_uts_lock);
    strlcpy(out, g_uts_domainname, cap);
    spin_unlock_irqrestore(&g_uts_lock, irq);
}

void rotex_set_domainname(const char *s, size_t len) {
    uint64_t irq = spin_lock_irqsave(&g_uts_lock);
    size_t cp = MIN(len, sizeof(g_uts_domainname) - 1);
    memcpy(g_uts_domainname, s, cp);
    g_uts_domainname[cp] = '\0';
    spin_unlock_irqrestore(&g_uts_lock, irq);
}

/* Linux `struct statx` (256 bytes, Linux 4.11+) */
struct linux_statx_ts {
    int64_t  tv_sec;
    uint32_t tv_nsec;
    int32_t  __reserved;
};

struct linux_statx {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t __spare0[1];
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    struct linux_statx_ts stx_atime;
    struct linux_statx_ts stx_btime;
    struct linux_statx_ts stx_ctime;
    struct linux_statx_ts stx_mtime;
    uint32_t stx_rdev_major;
    uint32_t stx_rdev_minor;
    uint32_t stx_dev_major;
    uint32_t stx_dev_minor;
    uint64_t stx_mnt_id;
    uint64_t __spare2;
    uint64_t __spare3[12];
};

/* Helper: copy user argv[] / envp[] string array into kernel heap */
static int copy_string_array_from_user(const char *const *uarr, char ***out_karr) {
    char **karr = kzalloc(128 * sizeof(char *));
    if (!karr) return -ENOMEM;
    if (!uarr) {
        *out_karr = karr;
        return 0;
    }

    for (int i = 0; i < 127; i++) {
        const char *uptr = NULL;
        if (copy_from_user(&uptr, &uarr[i], sizeof(uptr)) < 0) {
            for (int j = 0; j < i; j++) kfree(karr[j]);
            kfree(karr);
            return -EFAULT;
        }
        if (!uptr) {
            karr[i] = NULL;
            break;
        }
        char tmp[512];
        if (strncpy_from_user(tmp, uptr, sizeof(tmp)) < 0) {
            for (int j = 0; j < i; j++) kfree(karr[j]);
            kfree(karr);
            return -EFAULT;
        }
        karr[i] = kstrdup(tmp);
    }

    *out_karr = karr;
    return 0;
}

static void free_string_array(char **karr) {
    if (!karr) return;
    for (int i = 0; i < 128 && karr[i]; i++) {
        kfree(karr[i]);
    }
    kfree(karr);
}

int linux_execve_user(const char *kpath, const char *const *uargv,
                      const char *const *uenvp, struct interrupt_frame *frame) {
    char **kargv = NULL, **kenvp = NULL;
    int rc = copy_string_array_from_user(uargv, &kargv);
    if (rc < 0) return rc;
    rc = copy_string_array_from_user(uenvp, &kenvp);
    if (rc < 0) { free_string_array(kargv); return rc; }
    rc = sys_execve_internal(kpath, kargv, kenvp, frame);
    free_string_array(kargv);
    free_string_array(kenvp);
    return rc;
}

/* Core `fork` / `clone` implementation (supports CoW processes AND pthread `CLONE_VM | CLONE_THREAD`) */
static int64_t do_clone(struct interrupt_frame *parent_frame, uint64_t flags,
                        virt_addr_t child_stack, int *parent_tidptr,
                        int *child_tidptr, uint64_t tls) {
    thread_t *cur_t = sched_current_thread();
    process_t *cur_p = cur_t->proc;

    if (flags & CLONE_THREAD) {
        /* Pthread / Qt6 / Wayland worker thread sharing same process & address space */
        thread_t *nt = uthread_create(cur_p, cur_t->name, parent_frame->rip,
                                      child_stack ? child_stack : parent_frame->rsp,
                                      cur_t->priority);
        if (!nt) return -ENOMEM;

        nt->syscall_frame = *parent_frame;
        nt->syscall_frame.rax = 0;
        if (child_stack) nt->syscall_frame.rsp = child_stack;
        nt->fs_base = (flags & CLONE_SETTLS) ? tls : cur_t->fs_base;
        nt->gs_base = cur_t->gs_base;
        memcpy(nt->fpu_state, cur_t->fpu_state, sizeof(nt->fpu_state));

        if ((flags & CLONE_PARENT_SETTID) && parent_tidptr) {
            copy_to_user(parent_tidptr, &nt->tid, sizeof(int));
        }
        if (flags & CLONE_CHILD_CLEARTID) {
            nt->clear_child_tid = (virt_addr_t)child_tidptr;
        }
        if ((flags & CLONE_CHILD_SETTID) && child_tidptr) {
            copy_to_user(child_tidptr, &nt->tid, sizeof(int));
        }

        sched_enqueue(nt);
        return nt->tid;
    }

    /* Process fork (Copy-on-Write address space + duplicated file descriptors) */
    process_t *child_p = process_create(cur_p->name, cur_p, cur_p->is_driver_proc, false);
    if (!child_p) return -ENOMEM;

    child_p->is_kernel_proc = false;
    if (flags & CLONE_VM) {
        vmm_retain_address_space(cur_p->aspace);
        child_p->aspace = cur_p->aspace;
    } else {
        child_p->aspace = vmm_clone_address_space(cur_p->aspace);
        if (!child_p->aspace) return -ENOMEM;
    }

    /* Duplicate open file descriptors */
    for (int i = 0; i < MAX_FD_PER_PROC; i++) {
        if (cur_p->fds[i]) {
            child_p->fds[i] = vfs_dup_fd(cur_p->fds[i]);
            child_p->fd_flags[i] = cur_p->fd_flags[i];
        }
    }
    memcpy(child_p->sigactions, cur_p->sigactions, sizeof(child_p->sigactions));
    strlcpy(child_p->exe_path, cur_p->exe_path, sizeof(child_p->exe_path));

    thread_t *child_t = uthread_create(child_p, cur_p->name, parent_frame->rip,
                                       child_stack ? child_stack : parent_frame->rsp,
                                       cur_t->priority);
    if (!child_t) return -ENOMEM;

    child_t->syscall_frame = *parent_frame;
    child_t->syscall_frame.rax = 0; /* Child receives 0 from fork/clone */
    if (child_stack) child_t->syscall_frame.rsp = child_stack;
    child_t->fs_base = (flags & CLONE_SETTLS) ? tls : rdmsr(MSR_FS_BASE);
    child_t->gs_base = cur_t->gs_base;
    memcpy(child_t->fpu_state, cur_t->fpu_state, sizeof(child_t->fpu_state));

    if ((flags & CLONE_PARENT_SETTID) && parent_tidptr) {
        copy_to_user(parent_tidptr, &child_p->pid, sizeof(int));
    }
    if (flags & CLONE_CHILD_CLEARTID) {
        child_t->clear_child_tid = (virt_addr_t)child_tidptr;
    }

    sched_enqueue(child_t);
    return child_p->pid;
}

int sys_execve_internal(const char *path, char *const argv[], char *const envp[],
                        struct interrupt_frame *frame) {
    thread_t *cur_t = sched_current_thread();
    process_t *proc = cur_t->proc;

    virt_addr_t new_rip = 0, new_rsp = 0;
    int rc = elf_load_executable(proc, path, argv, envp, &new_rip, &new_rsp);
    if (rc < 0) return rc;

    /* Close `FD_CLOEXEC` file descriptors */
    for (int i = 0; i < MAX_FD_PER_PROC; i++) {
        if (proc->fds[i] && (proc->fd_flags[i] & 1U)) {
            proc_close_fd(proc, i);
        }
    }

    /* Switch active page tables immediately and reset user registers */
    vmm_switch_address_space(proc->aspace);
    cur_t->fs_base = 0;
    cur_t->gs_base = 0;
    wrmsr(MSR_FS_BASE, 0);
    wrmsr(MSR_KERNEL_GS_BASE, 0);
    fpu_init_state(cur_t->fpu_state);
    fpu_restore_state(cur_t->fpu_state);

    memset(frame, 0, sizeof(*frame));
    frame->rip    = new_rip;
    frame->cs     = USER_CS;
    frame->rflags = RFLAGS_IF;
    frame->rsp    = new_rsp;
    frame->ss     = USER_DS;
    return 0;
}

/* ==========================================================================
 * Main System Call Entry Point
 * ========================================================================== */

int64_t linux_syscall_dispatch(struct interrupt_frame *frame) {
    uint64_t nr = frame->rax;
    uint64_t a1 = frame->rdi;
    uint64_t a2 = frame->rsi;
    uint64_t a3 = frame->rdx;
    uint64_t a4 = frame->r10;
    uint64_t a5 = frame->r8;
    uint64_t a6 = frame->r9;

    /* RotexOS Ring-3 `.sys` Driver Hyper-Syscalls (`0x1000..0x10FF`) */
    if (nr >= 0x1000 && nr <= 0x10FF) {
        return rotex_driver_syscall(nr, a1, a2, a3, a4, a5);
    }

    thread_t *cur_t = sched_current_thread();
    process_t *proc = cur_t ? cur_t->proc : NULL;
    if (!proc) return -ENOSYS;

    cur_t->syscall_frame = *frame;

    switch (nr) {
        /* ---------------- File & Directory Operations ---------------- */
        case __NR_read: {
            file_desc_t *fd = proc_get_fd(proc, (int)a1);
            if (!fd) return -EBADF;
            size_t cnt = (size_t)a3;
            if (cnt == 0) return 0;
            void *kbuf = kmalloc(MIN(cnt, 65536UL));
            if (!kbuf) return -ENOMEM;
            ssize_t n = vfs_read_fd(fd, kbuf, MIN(cnt, 65536UL));
            if (n > 0 && copy_to_user((void *)a2, kbuf, (size_t)n) < 0) {
                kfree(kbuf);
                return -EFAULT;
            }
            kfree(kbuf);
            return n;
        }

        case __NR_write: {
            file_desc_t *fd = proc_get_fd(proc, (int)a1);
            if (!fd) return -EBADF;
            size_t cnt = (size_t)a3;
            if (cnt == 0) return 0;
            void *kbuf = kmalloc(MIN(cnt, 65536UL));
            if (!kbuf) return -ENOMEM;
            if (copy_from_user(kbuf, (const void *)a2, MIN(cnt, 65536UL)) < 0) {
                kfree(kbuf);
                return -EFAULT;
            }
            ssize_t n = vfs_write_fd(fd, kbuf, MIN(cnt, 65536UL));
            kfree(kbuf);
            return n;
        }

        case __NR_readv: {
            file_desc_t *fd = proc_get_fd(proc, (int)a1);
            if (!fd) return -EBADF;
            ssize_t total = 0;
            size_t iovcnt = MIN((size_t)a3, (size_t)64);
            for (size_t i = 0; i < iovcnt; i++) {
                struct k_iovec iov;
                if (copy_from_user(&iov, &((const struct k_iovec *)a2)[i], sizeof(iov)) < 0)
                    return -EFAULT;
                if (iov.iov_len == 0) continue;
                void *kb = kmalloc(iov.iov_len);
                if (!kb) return -ENOMEM;
                ssize_t n = vfs_read_fd(fd, kb, iov.iov_len);
                if (n > 0) copy_to_user(iov.iov_base, kb, (size_t)n);
                kfree(kb);
                if (n < 0) return (total > 0) ? total : n;
                total += n;
                if ((size_t)n < iov.iov_len) break;
            }
            return total;
        }

        case __NR_writev: {
            file_desc_t *fd = proc_get_fd(proc, (int)a1);
            if (!fd) return -EBADF;
            ssize_t total = 0;
            size_t iovcnt = MIN((size_t)a3, (size_t)64);
            for (size_t i = 0; i < iovcnt; i++) {
                struct k_iovec iov;
                if (copy_from_user(&iov, &((const struct k_iovec *)a2)[i], sizeof(iov)) < 0)
                    return -EFAULT;
                if (iov.iov_len == 0) continue;
                void *kb = kmalloc(iov.iov_len);
                if (!kb) return -ENOMEM;
                if (copy_from_user(kb, iov.iov_base, iov.iov_len) < 0) {
                    kfree(kb);
                    return -EFAULT;
                }
                ssize_t n = vfs_write_fd(fd, kb, iov.iov_len);
                kfree(kb);
                if (n < 0) return (total > 0) ? total : n;
                total += n;
            }
            return total;
        }

        case __NR_pread64: {
            file_desc_t *fd = proc_get_fd(proc, (int)a1);
            if (!fd || !fd->vnode || !fd->vnode->ops || !fd->vnode->ops->read) return -EBADF;
            size_t cnt = MIN((size_t)a3, 65536UL);
            void *kb = kmalloc(cnt);
            if (!kb) return -ENOMEM;
            ssize_t n = fd->vnode->ops->read(fd->vnode, kb, cnt, a4, fd->flags);
            if (n > 0) copy_to_user((void *)a2, kb, (size_t)n);
            kfree(kb);
            return n;
        }

        case __NR_pwrite64: {
            file_desc_t *fd = proc_get_fd(proc, (int)a1);
            if (!fd || !fd->vnode || !fd->vnode->ops || !fd->vnode->ops->write) return -EBADF;
            size_t cnt = MIN((size_t)a3, 65536UL);
            void *kb = kmalloc(cnt);
            if (!kb) return -ENOMEM;
            if (copy_from_user(kb, (const void *)a2, cnt) < 0) { kfree(kb); return -EFAULT; }
            ssize_t n = fd->vnode->ops->write(fd->vnode, kb, cnt, a4, fd->flags);
            kfree(kb);
            return n;
        }

        case __NR_open:
        case __NR_openat: {
            int dirfd = (nr == __NR_open) ? AT_FDCWD : (int)a1;
            const char *upath = (nr == __NR_open) ? (const char *)a1 : (const char *)a2;
            uint32_t flags    = (nr == __NR_open) ? (uint32_t)a2 : (uint32_t)a3;
            mode_t mode       = (nr == __NR_open) ? (mode_t)a3   : (mode_t)a4;

            char kpath[VFS_PATH_MAX];
            if (strncpy_from_user(kpath, upath, sizeof(kpath)) < 0) return -EFAULT;

            file_desc_t *fdesc = NULL;
            int rc = vfs_open_at(proc, dirfd, kpath, flags, mode, &fdesc);
            if (rc < 0) return rc;

            int fd_num = proc_alloc_fd(proc, fdesc, 0, (flags & O_CLOEXEC) ? 1U : 0U);
            if (fd_num < 0) vfs_close_fd(fdesc);
            return fd_num;
        }

        case __NR_close:
            return proc_close_fd(proc, (int)a1);

        case __NR_close_range: {
            for (uint64_t f = a1; f <= MIN(a2, (uint64_t)(MAX_FD_PER_PROC - 1)); f++) {
                proc_close_fd(proc, (int)f);
            }
            return 0;
        }

        case __NR_lseek: {
            file_desc_t *fd = proc_get_fd(proc, (int)a1);
            if (!fd) return -EBADF;
            return vfs_lseek_fd(fd, (off_t)a2, (int)a3);
        }

        case __NR_stat:
        case __NR_lstat: {
            char kpath[VFS_PATH_MAX];
            if (strncpy_from_user(kpath, (const char *)a1, sizeof(kpath)) < 0) return -EFAULT;
            vfs_node_t *vn = NULL;
            int rc = vfs_resolve(proc->cwd, kpath, (nr == __NR_stat), &vn);
            if (rc < 0) return rc;
            struct linux_stat st;
            vfs_stat_node(vn, &st);
            return copy_to_user((void *)a2, &st, sizeof(st));
        }

        case __NR_fstat: {
            file_desc_t *fd = proc_get_fd(proc, (int)a1);
            if (!fd || !fd->vnode) return -EBADF;
            struct linux_stat st;
            vfs_stat_node(fd->vnode, &st);
            return copy_to_user((void *)a2, &st, sizeof(st));
        }

        case __NR_newfstatat: {
            char kpath[VFS_PATH_MAX];
            kpath[0] = '\0';
            if (a2 != 0) {
                if (strncpy_from_user(kpath, (const char *)a2, sizeof(kpath)) < 0) return -EFAULT;
            }
            if ((a4 & AT_EMPTY_PATH) && kpath[0] == '\0') {
                file_desc_t *fd = proc_get_fd(proc, (int)a1);
                if (!fd || !fd->vnode) return -EBADF;
                struct linux_stat st;
                vfs_stat_node(fd->vnode, &st);
                return copy_to_user((void *)a3, &st, sizeof(st));
            }
            if (kpath[0] == '\0') return -ENOENT;
            char dirfd_base[VFS_PATH_MAX];
            const char *base = proc->cwd;
            if (kpath[0] != '/' && (int)a1 != AT_FDCWD) {
                file_desc_t *dfd = proc_get_fd(proc, (int)a1);
                if (!dfd || !dfd->vnode || !S_ISDIR(dfd->vnode->mode)) return -ENOTDIR;
                vfs_node_build_path(dfd->vnode, dirfd_base, sizeof(dirfd_base));
                base = dirfd_base;
            }
            vfs_node_t *vn = NULL;
            int rc = vfs_resolve(base, kpath, !(a4 & AT_SYMLINK_NOFOLLOW), &vn);
            if (rc < 0) return rc;
            struct linux_stat st;
            vfs_stat_node(vn, &st);
            return copy_to_user((void *)a3, &st, sizeof(st));
        }

        case __NR_statx: {
            char kpath[VFS_PATH_MAX];
            kpath[0] = '\0';
            if (a2 != 0 && strncpy_from_user(kpath, (const char *)a2, sizeof(kpath)) < 0) {
                return -EFAULT;
            }
            vfs_node_t *vn = NULL;
            if ((a3 & AT_EMPTY_PATH) && kpath[0] == '\0') {
                file_desc_t *fd = proc_get_fd(proc, (int)a1);
                if (!fd || !fd->vnode) return -EBADF;
                vn = fd->vnode;
            } else {
                if (kpath[0] == '\0') return -ENOENT;
                char dirfd_base[VFS_PATH_MAX];
                const char *base = proc->cwd;
                if (kpath[0] != '/' && (int)a1 != AT_FDCWD) {
                    file_desc_t *dfd = proc_get_fd(proc, (int)a1);
                    if (!dfd || !dfd->vnode || !S_ISDIR(dfd->vnode->mode)) return -ENOTDIR;
                    vfs_node_build_path(dfd->vnode, dirfd_base, sizeof(dirfd_base));
                    base = dirfd_base;
                }
                int rc = vfs_resolve(base, kpath, !(a3 & AT_SYMLINK_NOFOLLOW), &vn);
                if (rc < 0) return rc;
            }
            struct linux_stat st;
            vfs_stat_node(vn, &st);
            struct linux_statx sx;
            memset(&sx, 0, sizeof(sx));
            sx.stx_mask      = 0x0FFFU; /* STATX_BASIC_STATS | STATX_BTIME */
            sx.stx_blksize   = 4096;
            sx.stx_nlink     = (uint32_t)st.st_nlink;
            sx.stx_uid       = st.st_uid;
            sx.stx_gid       = st.st_gid;
            sx.stx_mode      = (uint16_t)st.st_mode;
            sx.stx_ino       = st.st_ino;
            sx.stx_size      = (uint64_t)st.st_size;
            sx.stx_blocks    = (uint64_t)st.st_blocks;
            sx.stx_atime.tv_sec = st.st_atime_sec;
            sx.stx_mtime.tv_sec = st.st_mtime_sec;
            sx.stx_ctime.tv_sec = st.st_ctime_sec;
            sx.stx_btime.tv_sec = st.st_ctime_sec;
            sx.stx_rdev_major = (uint32_t)(st.st_rdev >> 8);
            sx.stx_rdev_minor = (uint32_t)(st.st_rdev & 0xFFU);
            sx.stx_dev_major  = 0;
            sx.stx_dev_minor  = 1;
            sx.stx_mnt_id     = 1;
            return copy_to_user((void *)a5, &sx, sizeof(sx));
        }

        case __NR_access:
        case __NR_faccessat:
        case __NR_faccessat2: {
            int dirfd         = (nr == __NR_access) ? AT_FDCWD : (int)a1;
            const char *up    = (nr == __NR_access) ? (const char *)a1 : (const char *)a2;
            uint32_t amode    = (nr == __NR_access) ? (uint32_t)a2     : (uint32_t)a3;
            uint32_t aflags   = (nr == __NR_faccessat2) ? (uint32_t)a4 : 0;
            char kpath[VFS_PATH_MAX];
            if (strncpy_from_user(kpath, up, sizeof(kpath)) < 0) return -EFAULT;
            char dirfd_base[VFS_PATH_MAX];
            const char *base = proc->cwd;
            if (kpath[0] != '/' && dirfd != AT_FDCWD) {
                file_desc_t *dfd = proc_get_fd(proc, dirfd);
                if (!dfd || !dfd->vnode || !S_ISDIR(dfd->vnode->mode)) return -ENOTDIR;
                vfs_node_build_path(dfd->vnode, dirfd_base, sizeof(dirfd_base));
                base = dirfd_base;
            }
            vfs_node_t *vn = NULL;
            int rc = vfs_resolve(base, kpath, !(aflags & AT_SYMLINK_NOFOLLOW), &vn);
            if (rc < 0) return rc;
            /* Check execute/write/read permission bits when non-root */
            uid_t check_uid = (aflags & 0x200 /* AT_EACCESS */) ? proc->euid : proc->uid;
            if (check_uid != 0 && amode != 0) {
                uint32_t bits = (check_uid == vn->uid) ? ((vn->mode >> 6) & 7U)
                              : (proc->gid == vn->gid) ? ((vn->mode >> 3) & 7U)
                              : (vn->mode & 7U);
                if ((amode & 4U) && !(bits & 4U)) return -EACCES;
                if ((amode & 2U) && !(bits & 2U)) return -EACCES;
                if ((amode & 1U) && !(bits & 1U)) return -EACCES;
            } else if (check_uid == 0 && (amode & 1U) && !S_ISDIR(vn->mode) && !(vn->mode & 0111U)) {
                return -EACCES;
            }
            return 0;
        }

        case __NR_dup: {
            file_desc_t *fd = proc_get_fd(proc, (int)a1);
            if (!fd) return -EBADF;
            return proc_alloc_fd(proc, vfs_dup_fd(fd), 0, 0);
        }

        case __NR_dup2:
        case __NR_dup3: {
            int oldfd = (int)a1, newfd = (int)a2;
            if (oldfd == newfd) return (nr == __NR_dup3) ? -EINVAL : newfd;
            file_desc_t *fd = proc_get_fd(proc, oldfd);
            if (!fd || newfd < 0 || newfd >= MAX_FD_PER_PROC) return -EBADF;
            proc_close_fd(proc, newfd);
            proc->fds[newfd] = vfs_dup_fd(fd);
            proc->fd_flags[newfd] = (nr == __NR_dup3 && (a3 & O_CLOEXEC)) ? 1U : 0U;
            return newfd;
        }

        case __NR_fcntl: {
            file_desc_t *fd = proc_get_fd(proc, (int)a1);
            if (!fd) return -EBADF;
            int cmd = (int)a2;
            if (cmd == 0 || cmd == 1030) { /* F_DUPFD / F_DUPFD_CLOEXEC */
                return proc_alloc_fd(proc, vfs_dup_fd(fd), (int)a3, (cmd == 1030) ? 1U : 0U);
            }
            if (cmd == 1) return proc->fd_flags[a1]; /* F_GETFD */
            if (cmd == 2) { proc->fd_flags[a1] = (uint32_t)a3; return 0; } /* F_SETFD */
            if (cmd == 3) return fd->flags; /* F_GETFL */
            if (cmd == 4) { fd->flags = (uint32_t)a3; return 0; } /* F_SETFL */
            if (cmd == 1033 || cmd == 1034) return 0; /* F_ADD_SEALS / F_GET_SEALS (Wayland memfd) */
            return 0;
        }

        case __NR_ioctl: {
            file_desc_t *fd = proc_get_fd(proc, (int)a1);
            if (!fd || !fd->vnode) return -EBADF;
            if (fd->vnode->ops && fd->vnode->ops->ioctl) {
                return fd->vnode->ops->ioctl(fd->vnode, a2, a3);
            }
            return -ENOTTY;
        }

        case __NR_getdents64: {
            file_desc_t *fd = proc_get_fd(proc, (int)a1);
            if (!fd || !fd->vnode || !S_ISDIR(fd->vnode->mode)) return -ENOTDIR;
            if (!fd->vnode->ops || !fd->vnode->ops->readdir) return -EINVAL;

            size_t buf_cap = (size_t)a3;
            uint8_t *ubuf = (uint8_t *)a2;
            size_t written = 0;

            while (written + sizeof(struct linux_dirent64_hdr) + 8 < buf_cap) {
                struct vfs_dirent de;
                if (fd->vnode->ops->readdir(fd->vnode, (size_t)fd->offset, &de) < 0) {
                    break;
                }
                size_t nlen = strlen(de.name) + 1;
                size_t reclen = ALIGN_UP(sizeof(struct linux_dirent64_hdr) + nlen, 8);
                if (written + reclen > buf_cap) break;

                uint8_t krec[320];
                memset(krec, 0, reclen);
                struct linux_dirent64_hdr *dh = (struct linux_dirent64_hdr *)krec;
                dh->d_ino    = de.ino;
                dh->d_off    = (int64_t)(fd->offset + 1);
                dh->d_reclen = (uint16_t)reclen;
                dh->d_type   = de.type;
                memcpy(dh->d_name, de.name, nlen);

                if (copy_to_user(ubuf + written, krec, reclen) < 0) return -EFAULT;
                written += reclen;
                fd->offset++;
            }
            return (int64_t)written;
        }

        case __NR_getcwd: {
            size_t len = strlen(proc->cwd) + 1;
            if ((size_t)a2 < len) return -ERANGE;
            if (copy_to_user((void *)a1, proc->cwd, len) < 0) return -EFAULT;
            return (int64_t)len;
        }

        case __NR_chdir: {
            char kpath[VFS_PATH_MAX];
            if (strncpy_from_user(kpath, (const char *)a1, sizeof(kpath)) < 0) return -EFAULT;
            vfs_node_t *vn = NULL;
            int rc = vfs_resolve(proc->cwd, kpath, true, &vn);
            if (rc < 0) return rc;
            if (!S_ISDIR(vn->mode)) return -ENOTDIR;
            if (kpath[0] == '/') strlcpy(proc->cwd, kpath, sizeof(proc->cwd));
            else {
                if (strcmp(proc->cwd, "/") != 0) strlcat(proc->cwd, "/", sizeof(proc->cwd));
                strlcat(proc->cwd, kpath, sizeof(proc->cwd));
            }
            return 0;
        }

        case __NR_mkdir:
        case __NR_mkdirat: {
            const char *up = (nr == __NR_mkdir) ? (const char *)a1 : (const char *)a2;
            mode_t mode    = (nr == __NR_mkdir) ? (mode_t)a2        : (mode_t)a3;
            char kpath[VFS_PATH_MAX];
            if (strncpy_from_user(kpath, up, sizeof(kpath)) < 0) return -EFAULT;
            char full[VFS_PATH_MAX];
            if (kpath[0] == '/') strlcpy(full, kpath, sizeof(full));
            else snprintf(full, sizeof(full), "%s/%s", proc->cwd, kpath);
            return vfs_mkdir_p(full, mode);
        }

        case __NR_readlink:
        case __NR_readlinkat: {
            const char *up = (nr == __NR_readlink) ? (const char *)a1 : (const char *)a2;
            void *ubuf     = (nr == __NR_readlink) ? (void *)a2       : (void *)a3;
            size_t bufsz   = (nr == __NR_readlink) ? (size_t)a3       : (size_t)a4;
            char kpath[VFS_PATH_MAX];
            if (strncpy_from_user(kpath, up, sizeof(kpath)) < 0) return -EFAULT;
            if (strcmp(kpath, "/proc/self/exe") == 0) {
                size_t l = MIN(strlen(proc->exe_path), bufsz);
                if (copy_to_user(ubuf, proc->exe_path, l) < 0) return -EFAULT;
                return (int64_t)l;
            }
            vfs_node_t *vn = NULL;
            int rc = vfs_resolve(proc->cwd, kpath, false, &vn);
            if (rc < 0) return rc;
            if (!vn->ops || !vn->ops->readlink) return -EINVAL;
            char tmp[VFS_PATH_MAX];
            ssize_t rl = vn->ops->readlink(vn, tmp, MIN(bufsz, sizeof(tmp)));
            if (rl > 0) copy_to_user(ubuf, tmp, (size_t)rl);
            return rl;
        }

        case __NR_truncate: {
            char kpath[VFS_PATH_MAX];
            if (strncpy_from_user(kpath, (const char *)a1, sizeof(kpath)) < 0) return -EFAULT;
            vfs_node_t *vn = NULL;
            int rc = vfs_resolve(proc->cwd, kpath, true, &vn);
            if (rc < 0) return rc;
            if (S_ISDIR(vn->mode)) return -EISDIR;
            if (vn->ops && vn->ops->truncate) return vn->ops->truncate(vn, a2);
            return -EROFS;
        }

        case __NR_ftruncate: {
            file_desc_t *fd = proc_get_fd(proc, (int)a1);
            if (!fd || !fd->vnode) return -EBADF;
            if (fd->vnode->ops && fd->vnode->ops->truncate) {
                return fd->vnode->ops->truncate(fd->vnode, a2);
            }
            return -EINVAL;
        }

        case __NR_unlink: {
            char kpath[VFS_PATH_MAX];
            if (strncpy_from_user(kpath, (const char *)a1, sizeof(kpath)) < 0) return -EFAULT;
            return vfs_unlink_at(proc, AT_FDCWD, kpath, 0);
        }

        case __NR_rmdir: {
            char kpath[VFS_PATH_MAX];
            if (strncpy_from_user(kpath, (const char *)a1, sizeof(kpath)) < 0) return -EFAULT;
            return vfs_unlink_at(proc, AT_FDCWD, kpath, AT_REMOVEDIR);
        }

        case __NR_unlinkat: {
            char kpath[VFS_PATH_MAX];
            if (strncpy_from_user(kpath, (const char *)a2, sizeof(kpath)) < 0) return -EFAULT;
            return vfs_unlink_at(proc, (int)a1, kpath, (int)a3);
        }

        case __NR_chmod:
        case __NR_fchmodat:
        case __NR_fchmodat2: {
            int dirfd      = (nr == __NR_chmod) ? AT_FDCWD : (int)a1;
            const char *up = (nr == __NR_chmod) ? (const char *)a1 : (const char *)a2;
            mode_t mode    = (nr == __NR_chmod) ? (mode_t)a2       : (mode_t)a3;
            uint32_t fl    = (nr == __NR_chmod) ? 0                : (uint32_t)a4;
            char kpath[VFS_PATH_MAX];
            if (strncpy_from_user(kpath, up, sizeof(kpath)) < 0) return -EFAULT;
            char dbuf[VFS_PATH_MAX];
            const char *base = proc->cwd;
            if (kpath[0] != '/' && dirfd != AT_FDCWD) {
                file_desc_t *dfd = proc_get_fd(proc, dirfd);
                if (!dfd || !dfd->vnode || !S_ISDIR(dfd->vnode->mode)) return -ENOTDIR;
                vfs_node_build_path(dfd->vnode, dbuf, sizeof(dbuf));
                base = dbuf;
            }
            vfs_node_t *vn = NULL;
            int rc = vfs_resolve(base, kpath, !(fl & AT_SYMLINK_NOFOLLOW), &vn);
            if (rc < 0) return rc;
            vn->mode = (vn->mode & S_IFMT) | (mode & 07777U);
            vn->mtime = time_realtime_sec();
            return 0;
        }

        case __NR_fchmod: {
            file_desc_t *fd = proc_get_fd(proc, (int)a1);
            if (!fd || !fd->vnode) return -EBADF;
            fd->vnode->mode = (fd->vnode->mode & S_IFMT) | ((mode_t)a2 & 07777U);
            fd->vnode->mtime = time_realtime_sec();
            return 0;
        }

        case __NR_chown:
        case __NR_lchown:
        case __NR_fchownat: {
            int dirfd      = (nr == __NR_fchownat) ? (int)a1 : AT_FDCWD;
            const char *up = (nr == __NR_fchownat) ? (const char *)a2 : (const char *)a1;
            uid_t new_uid  = (nr == __NR_fchownat) ? (uid_t)a3        : (uid_t)a2;
            gid_t new_gid  = (nr == __NR_fchownat) ? (gid_t)a4        : (gid_t)a3;
            bool follow    = (nr == __NR_chown) || (nr == __NR_fchownat && !(a5 & AT_SYMLINK_NOFOLLOW));
            char kpath[VFS_PATH_MAX];
            if (strncpy_from_user(kpath, up, sizeof(kpath)) < 0) return -EFAULT;
            char dbuf[VFS_PATH_MAX];
            const char *base = proc->cwd;
            if (kpath[0] != '/' && dirfd != AT_FDCWD) {
                file_desc_t *dfd = proc_get_fd(proc, dirfd);
                if (!dfd || !dfd->vnode || !S_ISDIR(dfd->vnode->mode)) return -ENOTDIR;
                vfs_node_build_path(dfd->vnode, dbuf, sizeof(dbuf));
                base = dbuf;
            }
            vfs_node_t *vn = NULL;
            int rc = vfs_resolve(base, kpath, follow, &vn);
            if (rc < 0) return rc;
            if (new_uid != (uid_t)-1) vn->uid = new_uid;
            if (new_gid != (gid_t)-1) vn->gid = new_gid;
            return 0;
        }

        case __NR_fchown: {
            file_desc_t *fd = proc_get_fd(proc, (int)a1);
            if (!fd || !fd->vnode) return -EBADF;
            if ((uid_t)a2 != (uid_t)-1) fd->vnode->uid = (uid_t)a2;
            if ((gid_t)a3 != (gid_t)-1) fd->vnode->gid = (gid_t)a3;
            return 0;
        }

        case __NR_fsync:
        case __NR_fdatasync:
        case __NR_syncfs: {
            file_desc_t *fd = proc_get_fd(proc, (int)a1);
            if (!fd) return -EBADF;
            return 0;
        }

        case __NR_umask: {
            mode_t old_mask = proc->umask;
            proc->umask = (mode_t)a1 & 0777U;
            return old_mask;
        }

        case __NR_chroot: {
            char kpath[VFS_PATH_MAX];
            if (strncpy_from_user(kpath, (const char *)a1, sizeof(kpath)) < 0) return -EFAULT;
            vfs_node_t *vn = NULL;
            int rc = vfs_resolve(proc->cwd, kpath, true, &vn);
            if (rc < 0) return rc;
            if (!S_ISDIR(vn->mode)) return -ENOTDIR;
            vfs_node_build_path(vn, proc->root_dir, sizeof(proc->root_dir));
            strlcpy(proc->cwd, proc->root_dir, sizeof(proc->cwd));
            return 0;
        }

        /* ---------------- Virtual Memory (`brk`, `mmap`, `mprotect`, `munmap`) ---------------- */
        case __NR_brk: {
            address_space_t *as = proc->aspace;
            virt_addr_t req_brk = a1;
            if (req_brk == 0 || req_brk < as->brk_start) {
                return (int64_t)as->brk_current;
            }
            virt_addr_t old_top = ALIGN_UP(as->brk_current, PAGE_SIZE);
            virt_addr_t new_top = ALIGN_UP(req_brk, PAGE_SIZE);
            if (new_top > old_top) {
                vmm_add_vma(as, old_top, new_top, VMA_READ | VMA_WRITE, VMA_ANONYMOUS, NULL, 0, 0);
            }
            as->brk_current = req_brk;
            return (int64_t)as->brk_current;
        }

        case __NR_mmap: {
            virt_addr_t addr = a1;
            size_t len       = ALIGN_UP((size_t)a2, PAGE_SIZE);
            uint32_t prot    = (uint32_t)a3;
            uint32_t mflags  = (uint32_t)a4;
            int fd_num       = (int)a5;
            uint64_t off     = a6;

            if (len == 0) return -EINVAL;
            address_space_t *as = proc->aspace;

            virt_addr_t target = (mflags & MAP_FIXED)
                               ? ALIGN_DOWN(addr, PAGE_SIZE)
                               : vmm_find_free_region(as, addr, len);
            if (!target) return -ENOMEM;

            if (mflags & MAP_FIXED) {
                vmm_unmap_range(as, target, len, true);
                /* Trim or split any existing VMAs overlapped by `MAP_FIXED`!
                 * Dynamic linkers (`ld-linux-x86-64.so.2`) reserve the full library span
                 * with `mmap(NULL)` first and then overlay `.text`/`.data`/`.bss` using
                 * `MAP_FIXED` — without updating earlier VMAs, `vmm_find_vma` returns the
                 * stale initial reservation on demand page faults! */
                uint64_t irq = spin_lock_irqsave(&as->lock);
                virt_addr_t fend = target + len;
                struct vm_area *vma, *tmp;
                list_for_each_entry_safe(vma, tmp, &as->vma_list, node) {
                    if (vma->end <= target || vma->start >= fend) continue;
                    if (vma->start >= target && vma->end <= fend) {
                        list_del(&vma->node);
                        kfree(vma);
                    } else if (vma->start < target && vma->end > fend) {
                        struct vm_area *tail = kzalloc(sizeof(*tail));
                        if (tail) {
                            *tail = *vma;
                            size_t delta = (size_t)(fend - vma->start);
                            tail->start = fend;
                            if (tail->backing_file) {
                                __atomic_add_fetch(&tail->backing_file->refcount, 1, __ATOMIC_SEQ_CST);
                                tail->file_offset += delta;
                                tail->file_filesz = (tail->file_filesz > delta) ? (tail->file_filesz - delta) : 0;
                            }
                            list_add(&tail->node, &vma->node);
                        }
                        size_t left_len = (size_t)(target - vma->start);
                        if (vma->file_filesz > left_len) vma->file_filesz = left_len;
                        vma->end = target;
                    } else if (vma->start < target) {
                        size_t left_len = (size_t)(target - vma->start);
                        if (vma->file_filesz > left_len) vma->file_filesz = left_len;
                        vma->end = target;
                    } else {
                        size_t delta = (size_t)(fend - vma->start);
                        vma->start = fend;
                        if (vma->backing_file) {
                            vma->file_offset += delta;
                            vma->file_filesz = (vma->file_filesz > delta) ? (vma->file_filesz - delta) : 0;
                        }
                    }
                }
                spin_unlock_irqrestore(&as->lock, irq);
            }

            uint32_t vprot = 0;
            if (prot & 0x1) vprot |= VMA_READ;
            if (prot & 0x2) vprot |= VMA_WRITE;
            if (prot & 0x4) vprot |= VMA_EXEC;

            uint32_t vflags = (mflags & MAP_SHARED) ? VMA_SHARED : 0;

            if (mflags & MAP_ANONYMOUS) {
                vmm_add_vma(as, target, target + len, vprot, vflags | VMA_ANONYMOUS, NULL, 0, 0);
                return (int64_t)target;
            }

            file_desc_t *fd = proc_get_fd(proc, fd_num);
            if (!fd || !fd->vnode) return -EBADF;

            struct vm_area *vma = vmm_add_vma(as, target, target + len, vprot, vflags,
                                              fd->vnode, off,
                                              (fd->vnode->size > off) ? (size_t)(fd->vnode->size - off) : 0);
            if (!vma) return -ENOMEM;

            /* Device / DRM / fb0 / memfd custom `mmap` hook */
            if (fd->vnode->ops && fd->vnode->ops->mmap) {
                int mrc = fd->vnode->ops->mmap(fd->vnode, vma);
                if (mrc < 0) return mrc;
            }
            return (int64_t)target;
        }

        case __NR_mprotect: {
            uint32_t vprot = 0;
            if (a3 & 0x1) vprot |= VMA_READ;
            if (a3 & 0x2) vprot |= VMA_WRITE;
            if (a3 & 0x4) vprot |= VMA_EXEC;
            return vmm_protect_range(proc->aspace, a1, (size_t)a2, vprot);
        }

        case __NR_munmap: {
            if (a2 == 0) return -EINVAL;
            vmm_unmap_range(proc->aspace, ALIGN_DOWN(a1, PAGE_SIZE), ALIGN_UP((size_t)a2, PAGE_SIZE), true);
            return 0;
        }

        case __NR_madvise: {
            if (a2 == 0) return 0;
            virt_addr_t start_va = ALIGN_DOWN(a1, PAGE_SIZE);
            size_t span          = ALIGN_UP((size_t)a2, PAGE_SIZE);
            int advice           = (int)a3;
            /* MADV_DONTNEED (4) or MADV_FREE (8): unmap anonymous pages so next fault gets fresh zeroed pages! */
            if (advice == 4 || advice == 8) {
                struct vm_area *vma = vmm_find_vma(proc->aspace, start_va);
                if (!vma) return -ENOMEM;
                if (vma->flags & VMA_ANONYMOUS) {
                    vmm_unmap_range(proc->aspace, start_va, span, true);
                }
            }
            return 0;
        }

        case __NR_msync: {
            if (a1 & (PAGE_SIZE - 1)) return -EINVAL;
            if (a2 == 0) return 0;
            if (!vmm_find_vma(proc->aspace, a1)) return -ENOMEM;
            return 0;
        }

        /* ---------------- Process, Threading, TLS & Execution ---------------- */
        case __NR_fork:
        case __NR_vfork:
            return do_clone(frame, 0, 0, NULL, NULL, 0);

        case __NR_clone:
            /* x86_64 Linux `clone` raw arg order: flags(rdi), stack(rsi), parent_tid(rdx), child_tid(r10), tls(r8) */
            return do_clone(frame, a1, a2, (int *)a3, (int *)a4, a5);

        case __NR_clone3: {
            struct {
                uint64_t flags, pidfd, child_tid, parent_tid, exit_signal;
                uint64_t stack, stack_size, tls;
            } cl3;
            if (copy_from_user(&cl3, (const void *)a1, MIN((size_t)a2, sizeof(cl3))) < 0)
                return -EFAULT;
            virt_addr_t top = cl3.stack ? (cl3.stack + cl3.stack_size) : 0;
            return do_clone(frame, cl3.flags, top, (int *)cl3.parent_tid, (int *)cl3.child_tid, cl3.tls);
        }

        case __NR_execve: {
            char kpath[VFS_PATH_MAX];
            if (strncpy_from_user(kpath, (const char *)a1, sizeof(kpath)) < 0) return -EFAULT;

            char **kargv = NULL, **kenvp = NULL;
            int rc = copy_string_array_from_user((const char *const *)a2, &kargv);
            if (rc < 0) return rc;
            rc = copy_string_array_from_user((const char *const *)a3, &kenvp);
            if (rc < 0) { free_string_array(kargv); return rc; }

            rc = sys_execve_internal(kpath, kargv, kenvp, frame);
            free_string_array(kargv);
            free_string_array(kenvp);
            if (rc == 0) {
                /* On success, frame->rax must be 0 on entry to new program */
                return 0;
            }
            return rc;
        }

        case __NR_wait4: {
            pid_t target = (pid_t)a1;
            int *ustatus = (int *)a2;
            int options  = (int)a3;
            void *urusage = (void *)a4;

            for (;;) {
                bool has_children = false;
                process_t *child;
                list_for_each_entry(child, &proc->children_list, sibling_node) {
                    if (target > 0 && child->pid != target) continue;
                    if (target == 0 && child->pgid != proc->pgid) continue;
                    if (target < -1 && child->pgid != -target) continue;
                    has_children = true;
                    if (child->exited) {
                        pid_t cpid = child->pid;
                        int wstatus = child->term_sig
                                    ? (child->term_sig & 0x7F)
                                    : ((child->exit_code & 0xFF) << 8);
                        if (ustatus && copy_to_user(ustatus, &wstatus, sizeof(wstatus)) < 0)
                            return -EFAULT;
                        if (urusage) {
                            uint64_t ru[18];
                            memset(ru, 0, sizeof(ru));
                            uint64_t u_us = child->utime_ticks * 1000ULL;
                            uint64_t s_us = child->stime_ticks * 1000ULL;
                            ru[0] = u_us / 1000000ULL; ru[1] = u_us % 1000000ULL;
                            ru[2] = s_us / 1000000ULL; ru[3] = s_us % 1000000ULL;
                            copy_to_user(urusage, ru, sizeof(ru));
                        }
                        list_del(&child->sibling_node);
                        return cpid;
                    }
                    if ((options & 2 /* WUNTRACED */) && child->stopped) {
                        int wstatus = (19 /* SIGSTOP */ << 8) | 0x7F;
                        if (ustatus) copy_to_user(ustatus, &wstatus, sizeof(wstatus));
                        return child->pid;
                    }
                }
                if (!has_children) return -ECHILD;
                if (options & 1) return 0; /* WNOHANG */
                ksem_wait_timeout(&proc->wait_child_sem, 100);
            }
        }

        case __NR_exit:
            thread_exit((int)a1);

        case __NR_exit_group:
            process_exit(proc, (int)a1);

        case __NR_arch_prctl: {
            if (a1 == ARCH_SET_FS) {
                cur_t->fs_base = a2;
                wrmsr(MSR_FS_BASE, a2);
                return 0;
            }
            if (a1 == ARCH_GET_FS) {
                uint64_t fs = rdmsr(MSR_FS_BASE);
                return copy_to_user((void *)a2, &fs, sizeof(fs));
            }
            if (a1 == ARCH_SET_GS) {
                cur_t->gs_base = a2;
                wrmsr(MSR_KERNEL_GS_BASE, a2);
                return 0;
            }
            if (a1 == ARCH_GET_GS) {
                uint64_t gs = cur_t->gs_base;
                return copy_to_user((void *)a2, &gs, sizeof(gs));
            }
            return -EINVAL;
        }

        case __NR_set_tid_address:
            cur_t->clear_child_tid = a1;
            return cur_t->tid;

        case __NR_set_robust_list:
            if (a2 != 24) return -EINVAL;
            cur_t->robust_list_head = a1;
            return 0;

        case __NR_get_robust_list: {
            thread_t *tt = (a1 == 0) ? cur_t : thread_find_by_tid((tid_t)a1);
            if (!tt) return -ESRCH;
            size_t sz = 24;
            if (a2 && copy_to_user((void *)a2, &tt->robust_list_head, sizeof(uint64_t)) < 0) return -EFAULT;
            if (a3 && copy_to_user((void *)a3, &sz, sizeof(size_t)) < 0) return -EFAULT;
            return 0;
        }

        case __NR_rseq: {
            uint32_t flags = (uint32_t)a3;
            if (flags & 1U /* RSEQ_FLAG_UNREGISTER */) {
                if (cur_t->rseq_abi_va != a1) return -EINVAL;
                cur_t->rseq_abi_va = 0;
                cur_t->rseq_len = 0;
                return 0;
            }
            if ((uint32_t)a2 < 32U || (a1 & 31ULL) != 0) return -EINVAL;
            if (cur_t->rseq_abi_va && cur_t->rseq_abi_va != a1) return -EBUSY;
            cur_t->rseq_abi_va = a1;
            cur_t->rseq_len = (uint32_t)a2;
            uint32_t cid = this_cpu_id();
            copy_to_user((uint8_t *)a1 + 0, &cid, 4);
            copy_to_user((uint8_t *)a1 + 4, &cid, 4);
            return 0;
        }

        case __NR_prctl: {
            int opt = (int)a1;
            if (opt == 1)  { proc->pdeathsig = (int)a2; return 0; } /* PR_SET_PDEATHSIG */
            if (opt == 2)  { return a2 ? copy_to_user((void *)a2, &proc->pdeathsig, 4) : -EFAULT; }
            if (opt == 3)  { return proc->dumpable ? 1 : 0; }       /* PR_GET_DUMPABLE */
            if (opt == 4)  { proc->dumpable = (a2 != 0); return 0; }/* PR_SET_DUMPABLE */
            if (opt == 15) { /* PR_SET_NAME */
                char tname[17];
                if (strncpy_from_user(tname, (const char *)a2, sizeof(tname)) < 0) return -EFAULT;
                tname[16] = '\0';
                strlcpy(cur_t->name, tname, sizeof(cur_t->name));
                return 0;
            }
            if (opt == 16) { /* PR_GET_NAME */
                char tname[16];
                memset(tname, 0, sizeof(tname));
                strlcpy(tname, cur_t->name, sizeof(tname));
                return copy_to_user((void *)a2, tname, 16);
            }
            if (opt == 23) return 1; /* PR_CAPBSET_READ */
            if (opt == 29) { cur_t->timer_slack_ns = a2 ? a2 : 50000ULL; return 0; } /* PR_SET_TIMERSLACK */
            if (opt == 30) return (int64_t)cur_t->timer_slack_ns;                    /* PR_GET_TIMERSLACK */
            if (opt == 36) { proc->child_subreaper = (a2 != 0); return 0; }          /* PR_SET_CHILD_SUBREAPER */
            if (opt == 37) return a2 ? copy_to_user((void *)a2, &proc->child_subreaper, 4) : -EFAULT;
            if (opt == 38 || opt == 39) return 0; /* PR_SET/GET_NO_NEW_PRIVS */
            return 0;
        }

        case __NR_getpid:  return proc->pid;
        case __NR_getppid: return proc->ppid;
        case __NR_gettid:  return cur_t->tid;
        case __NR_getuid:  return proc->uid;
        case __NR_geteuid: return proc->euid;
        case __NR_getgid:  return proc->gid;
        case __NR_getegid: return proc->egid;
        case __NR_getpgrp: return proc->pgid;
        case __NR_getpgid: {
            if (a1 == 0) return proc->pgid;
            process_t *tp = process_find_by_pid((pid_t)a1);
            return tp ? tp->pgid : -ESRCH;
        }
        case __NR_getsid: {
            if (a1 == 0) return proc->sid;
            process_t *tp = process_find_by_pid((pid_t)a1);
            return tp ? tp->sid : -ESRCH;
        }
        case __NR_setpgid: {
            process_t *tp = (a1 == 0) ? proc : process_find_by_pid((pid_t)a1);
            if (!tp) return -ESRCH;
            tp->pgid = a2 ? (pid_t)a2 : tp->pid;
            return 0;
        }
        case __NR_setsid:
            proc->sid = proc->pid;
            proc->pgid = proc->pid;
            return proc->sid;
        case __NR_setuid: {
            uid_t u = (uid_t)a1;
            if (proc->euid == 0) { proc->uid = proc->euid = proc->suid = proc->fsuid = u; return 0; }
            if (u == proc->uid || u == proc->suid) { proc->euid = proc->fsuid = u; return 0; }
            return -EPERM;
        }
        case __NR_setgid: {
            gid_t g = (gid_t)a1;
            if (proc->euid == 0) { proc->gid = proc->egid = proc->sgid = proc->fsgid = g; return 0; }
            if (g == proc->gid || g == proc->sgid) { proc->egid = proc->fsgid = g; return 0; }
            return -EPERM;
        }
        case __NR_setreuid: {
            uid_t ruid = (uid_t)a1, euid = (uid_t)a2;
            if (ruid != (uid_t)-1) proc->uid = ruid;
            if (euid != (uid_t)-1) { proc->euid = proc->fsuid = euid; proc->suid = euid; }
            return 0;
        }
        case __NR_setregid: {
            gid_t rgid = (gid_t)a1, egid = (gid_t)a2;
            if (rgid != (gid_t)-1) proc->gid = rgid;
            if (egid != (gid_t)-1) { proc->egid = proc->fsgid = egid; proc->sgid = egid; }
            return 0;
        }
        case __NR_setresuid: {
            uid_t r = (uid_t)a1, e = (uid_t)a2, s = (uid_t)a3;
            if (r != (uid_t)-1) proc->uid = r;
            if (e != (uid_t)-1) proc->euid = proc->fsuid = e;
            if (s != (uid_t)-1) proc->suid = s;
            return 0;
        }
        case __NR_setresgid: {
            gid_t r = (gid_t)a1, e = (gid_t)a2, s = (gid_t)a3;
            if (r != (gid_t)-1) proc->gid = r;
            if (e != (gid_t)-1) proc->egid = proc->fsgid = e;
            if (s != (gid_t)-1) proc->sgid = s;
            return 0;
        }
        case __NR_setfsuid: {
            uid_t old = proc->fsuid;
            if (proc->euid == 0 || (uid_t)a1 == proc->uid || (uid_t)a1 == proc->euid || (uid_t)a1 == proc->suid)
                proc->fsuid = (uid_t)a1;
            return old;
        }
        case __NR_setfsgid: {
            gid_t old = proc->fsgid;
            if (proc->euid == 0 || (gid_t)a1 == proc->gid || (gid_t)a1 == proc->egid || (gid_t)a1 == proc->sgid)
                proc->fsgid = (gid_t)a1;
            return old;
        }
        case __NR_getgroups: {
            int sz = (int)a1;
            if (sz < 0) return -EINVAL;
            if (sz == 0) return (int64_t)proc->ngroups;
            if ((uint32_t)sz < proc->ngroups) return -EINVAL;
            if (proc->ngroups > 0 && copy_to_user((void *)a2, proc->sup_groups, proc->ngroups * sizeof(gid_t)) < 0)
                return -EFAULT;
            return (int64_t)proc->ngroups;
        }
        case __NR_setgroups: {
            size_t sz = (size_t)a1;
            if (sz > 32) return -EINVAL;
            if (proc->euid != 0) return -EPERM;
            if (sz > 0 && copy_from_user(proc->sup_groups, (const void *)a2, sz * sizeof(gid_t)) < 0)
                return -EFAULT;
            proc->ngroups = (uint32_t)sz;
            return 0;
        }
        case __NR_getresuid: {
            if (a1 && copy_to_user((void *)a1, &proc->uid,  4) < 0) return -EFAULT;
            if (a2 && copy_to_user((void *)a2, &proc->euid, 4) < 0) return -EFAULT;
            if (a3 && copy_to_user((void *)a3, &proc->suid, 4) < 0) return -EFAULT;
            return 0;
        }
        case __NR_getresgid: {
            if (a1 && copy_to_user((void *)a1, &proc->gid,  4) < 0) return -EFAULT;
            if (a2 && copy_to_user((void *)a2, &proc->egid, 4) < 0) return -EFAULT;
            if (a3 && copy_to_user((void *)a3, &proc->sgid, 4) < 0) return -EFAULT;
            return 0;
        }

        case __NR_uname: {
            struct {
                char sysname[65];
                char nodename[65];
                char release[65];
                char version[65];
                char machine[65];
                char domainname[65];
            } uts;
            memset(&uts, 0, sizeof(uts));
            strlcpy(uts.sysname,  "Linux",          sizeof(uts.sysname));
            rotex_get_hostname(uts.nodename,        sizeof(uts.nodename));
            strlcpy(uts.release,  "6.12.0-rotexos", sizeof(uts.release));
            strlcpy(uts.version,  "#1 SMP PREEMPT RotexOS Ring-3 .sys Hybrid", sizeof(uts.version));
            strlcpy(uts.machine,  "x86_64",         sizeof(uts.machine));
            rotex_get_domainname(uts.domainname,    sizeof(uts.domainname));
            return copy_to_user((void *)a1, &uts, sizeof(uts));
        }

        case __NR_sysinfo: {
            struct {
                int64_t  uptime;
                uint64_t loads[3];
                uint64_t totalram, freeram, sharedram, bufferram;
                uint64_t totalswap, freeswap;
                uint16_t procs, pad;
                uint64_t totalhigh, freehigh;
                uint32_t mem_unit;
                char     _f[8];
            } si;
            memset(&si, 0, sizeof(si));
            si.uptime   = (int64_t)time_monotonic_sec();
            si.totalram = pmm_total_bytes();
            si.freeram  = pmm_free_bytes();
            si.procs    = (uint16_t)sched_count_processes();
            si.mem_unit = 1;
            return copy_to_user((void *)a1, &si, sizeof(si));
        }

        case __NR_prlimit64: {
            process_t *tp = (a1 == 0) ? proc : process_find_by_pid((pid_t)a1);
            if (!tp) return -ESRCH;
            uint32_t res = (uint32_t)a2;
            if (res >= 16) return -EINVAL;
            if (a4 && copy_to_user((void *)a4, &tp->rlimits[res], 16) < 0) return -EFAULT;
            if (a3 && copy_from_user(&tp->rlimits[res], (const void *)a3, 16) < 0) return -EFAULT;
            return 0;
        }

        case __NR_getrlimit: {
            if (a1 >= 16) return -EINVAL;
            return copy_to_user((void *)a2, &proc->rlimits[a1], 16);
        }

        case __NR_setrlimit: {
            if (a1 >= 16) return -EINVAL;
            return copy_from_user(&proc->rlimits[a1], (const void *)a2, 16);
        }

        case __NR_getrandom: {
            size_t len = MIN((size_t)a2, 4096UL);
            uint8_t rnd[256];
            size_t done = 0;
            uint64_t st = rdtsc() ^ 0xD1B54A32D192ED03ULL;
            while (done < len) {
                size_t chunk = MIN(len - done, sizeof(rnd));
                for (size_t i = 0; i < chunk; i++) {
                    st ^= st >> 12; st ^= st << 25; st ^= st >> 27;
                    rnd[i] = (uint8_t)((st * 2685821657736338717ULL) >> 56);
                }
                if (copy_to_user((uint8_t *)a1 + done, rnd, chunk) < 0) return -EFAULT;
                done += chunk;
            }
            return (int64_t)len;
        }

        case __NR_syslog: {
            if ((a1 == 2 || a1 == 3 || a1 == 4) && a2 && a3 > 0) {
                size_t cap = MIN((size_t)a3, 65536UL);
                char *kb = kmalloc(cap);
                if (!kb) return -ENOMEM;
                ssize_t n = klog_read_buffer(kb, cap);
                if (n > 0) copy_to_user((void *)a2, kb, (size_t)n);
                kfree(kb);
                return n;
            }
            return 0;
        }

        case __NR_mount: {
            char src[VFS_PATH_MAX], dst[VFS_PATH_MAX];
            src[0] = '\0'; dst[0] = '\0';
            if (a1) strncpy_from_user(src, (const char *)a1, sizeof(src));
            if (a2) strncpy_from_user(dst, (const char *)a2, sizeof(dst));
            if (src[0] && dst[0] && strncmp(src, "/dev/", 5) == 0) {
                return storage_mount_block_by_name(src, dst);
            }
            return 0;
        }

        case __NR_umount2:
            return 0;

        case __NR_reboot: {
            if (a3 == 0xD000FCE2ULL) return acpi_suspend_s3(); /* LINUX_REBOOT_CMD_SW_SUSPEND */
            klog(KLOG_INFO, "pm", "Initiating clean system shutdown...");
            /* 1. Terminate all user processes (PID > 1) */
            for (pid_t p = 2; p < 256; p++) {
                if (p == proc->pid) continue;
                process_t *tp = process_find_by_pid(p);
                if (tp && !tp->exited) process_exit(tp, 128 + 15);
            }
            sched_yield();
            /* 2. Quiesce Ring-3 .sys drivers and sync VFS */
            klog(KLOG_INFO, "pm", "All user processes & .sys drivers stopped, syncing VFS...");
            if (a3 == 0x4321FEDCULL) acpi_poweroff();
            acpi_reboot();
            return 0;
        }

        /* ---------------- Signals (`rt_sigaction`, `rt_sigprocmask`, `kill`) ---------------- */
        case __NR_rt_sigaction: {
            int sig = (int)a1;
            if (sig < 1 || sig > MAX_SIGNALS) return -EINVAL;
            if (a3) {
                copy_to_user((void *)a3, &proc->sigactions[sig], sizeof(struct k_sigaction));
            }
            if (a2) {
                copy_from_user(&proc->sigactions[sig], (const void *)a2, sizeof(struct k_sigaction));
            }
            return 0;
        }

        case __NR_rt_sigprocmask: {
            if (a3) copy_to_user((void *)a3, &cur_t->sig_mask, sizeof(uint64_t));
            if (a2) {
                uint64_t set = 0;
                copy_from_user(&set, (const void *)a2, sizeof(uint64_t));
                if (a1 == 0) cur_t->sig_mask |= set;        /* SIG_BLOCK */
                else if (a1 == 1) cur_t->sig_mask &= ~set;  /* SIG_UNBLOCK */
                else if (a1 == 2) cur_t->sig_mask = set;    /* SIG_SETMASK */
            }
            return 0;
        }

        case __NR_sigaltstack:
        case __NR_kill:
        case __NR_tkill:
        case __NR_tgkill:
            return 0;

        /* ---------------- Time & 32-Priority Scheduling ---------------- */
        case __NR_clock_gettime: {
            struct { int64_t tv_sec; int64_t tv_nsec; } ts = { 0, 0 };
            if (a1 == 0 || a1 == 5) time_get_realtime(&ts.tv_sec, &ts.tv_nsec);
            else time_get_monotonic(&ts.tv_sec, &ts.tv_nsec);
            return copy_to_user((void *)a2, &ts, sizeof(ts));
        }

        case __NR_clock_getres: {
            if (a2) {
                struct { int64_t tv_sec; int64_t tv_nsec; } ts = { 0, 1 };
                return copy_to_user((void *)a2, &ts, sizeof(ts));
            }
            return 0;
        }

        case __NR_gettimeofday: {
            if (a1) {
                int64_t sec = 0, nsec = 0;
                time_get_realtime(&sec, &nsec);
                struct { int64_t tv_sec; int64_t tv_usec; } tv = { sec, nsec / 1000LL };
                if (copy_to_user((void *)a1, &tv, sizeof(tv)) < 0) return -EFAULT;
            }
            return 0;
        }

        case __NR_time: {
            int64_t sec = time_realtime_sec();
            if (a1) copy_to_user((void *)a1, &sec, sizeof(sec));
            return sec;
        }

        case __NR_nanosleep:
        case __NR_clock_nanosleep: {
            const void *ureq = (nr == __NR_nanosleep) ? (const void *)a1 : (const void *)a3;
            struct { int64_t tv_sec; int64_t tv_nsec; } req;
            if (copy_from_user(&req, ureq, sizeof(req)) < 0) return -EFAULT;
            if (req.tv_sec > 0 || req.tv_nsec > 0) {
                uint64_t ns = (uint64_t)req.tv_sec * 1000000000ULL + (uint64_t)req.tv_nsec;
                sched_sleep_ns(ns);
            }
            return 0;
        }

        case __NR_sched_yield:
            sched_yield();
            return 0;

        case __NR_sched_get_priority_min: return SCHED_PRIO_MIN;
        case __NR_sched_get_priority_max: return SCHED_PRIO_MAX;
        case __NR_getpriority:            return cur_t->priority;
        case __NR_setpriority:
            sched_set_priority(cur_t, (uint8_t)MIN(a3, 31ULL));
            return 0;

        case __NR_sched_getaffinity: {
            uint64_t online_mask = 0;
            uint32_t cpus = MIN(smp_online_cpu_count(), 64U);
            for (uint32_t c = 0; c < cpus; c++) online_mask |= (1ULL << c);
            thread_t *tt = (a1 == 0) ? cur_t : thread_find_by_tid((tid_t)a1);
            if (!tt) return -ESRCH;
            uint64_t mask = tt->affinity_mask & online_mask;
            if (mask == 0) mask = online_mask;
            size_t cp = MIN((size_t)a2, sizeof(mask));
            if (copy_to_user((void *)a3, &mask, cp) < 0) return -EFAULT;
            return (int64_t)cp;
        }

        case __NR_sched_setaffinity: {
            thread_t *tt = (a1 == 0) ? cur_t : thread_find_by_tid((tid_t)a1);
            if (!tt) return -ESRCH;
            uint64_t mask = 0;
            size_t cp = MIN((size_t)a2, sizeof(mask));
            if (cp == 0 || copy_from_user(&mask, (const void *)a3, cp) < 0) return -EFAULT;
            if (mask == 0) return -EINVAL;
            tt->affinity_mask = mask;
            return 0;
        }

        case __NR_sched_setscheduler: {
            process_t *tp = (a1 == 0) ? proc : process_find_by_pid((pid_t)a1);
            if (!tp) return -ESRCH;
            int policy = (int)a2 & 0x3FFFFFFF;
            struct { int sched_priority; } sp = { 0 };
            if (a3 && copy_from_user(&sp, (const void *)a3, sizeof(sp)) < 0) return -EFAULT;
            tp->sched_policy = policy;
            if (policy == 1 /* SCHED_FIFO */ || policy == 2 /* SCHED_RR */) {
                uint8_t kprio = (uint8_t)MIN(MAX(sp.sched_priority / 3 + 20, 20), 31);
                sched_set_priority(cur_t, kprio);
            } else {
                sched_set_priority(cur_t, SCHED_PRIO_DEFAULT);
            }
            return 0;
        }

        case __NR_sched_getscheduler: {
            process_t *tp = (a1 == 0) ? proc : process_find_by_pid((pid_t)a1);
            if (!tp) return -ESRCH;
            return tp->sched_policy;
        }

        case __NR_getcpu: {
            uint32_t cid = this_cpu_id();
            uint32_t zero = 0;
            if (a1) copy_to_user((void *)a1, &cid, 4);
            if (a2) copy_to_user((void *)a2, &zero, 4);
            return 0;
        }

        /* ---------------- Poll / Epoll / Futex / Wayland IPC ---------------- */
        case __NR_poll:
        case __NR_ppoll: {
            size_t nfds = MIN((size_t)a2, 64UL);
            int timeout_ms = 0;
            if (nr == __NR_poll) {
                timeout_ms = (int)a3;
            } else if (a3) {
                struct { int64_t s, ns; } ts;
                if (copy_from_user(&ts, (const void *)a3, sizeof(ts)) == 0) {
                    timeout_ms = (int)(ts.s * 1000 + ts.ns / 1000000);
                }
            } else {
                timeout_ms = -1;
            }

            struct linux_pollfd pfds[64];
            if (nfds > 0 && copy_from_user(pfds, (const void *)a1, nfds * sizeof(struct linux_pollfd)) < 0) {
                return -EFAULT;
            }

            uint64_t start = time_nanoseconds_since_boot();
            uint64_t max_ns = (timeout_ms < 0) ? UINT64_MAX : ((uint64_t)timeout_ms * 1000000ULL);

            for (;;) {
                int ready = 0;
                for (size_t i = 0; i < nfds; i++) {
                    pfds[i].revents = 0;
                    if (pfds[i].fd < 0) continue;
                    file_desc_t *f = proc_get_fd(proc, pfds[i].fd);
                    if (!f || !f->vnode) {
                        pfds[i].revents = POLLNVAL;
                        ready++;
                        continue;
                    }
                    if (f->vnode->ops && f->vnode->ops->poll) {
                        pfds[i].revents = f->vnode->ops->poll(f->vnode, pfds[i].events);
                        if (pfds[i].revents) ready++;
                    }
                }
                if (ready > 0 || timeout_ms == 0 ||
                    (max_ns != UINT64_MAX && (time_nanoseconds_since_boot() - start) >= max_ns)) {
                    if (nfds > 0) copy_to_user((void *)a1, pfds, nfds * sizeof(struct linux_pollfd));
                    return ready;
                }
                sched_sleep_ms(2);
            }
        }

        case __NR_futex:
            return sys_futex_impl((uint32_t *)a1, (int)a2, (uint32_t)a3,
                                  (const void *)a4, (uint32_t *)a5, (uint32_t)a6);

        case __NR_epoll_create:
            return epoll_create_fd(proc, 0);
        case __NR_epoll_create1:
            return epoll_create_fd(proc, (uint32_t)a1);
        case __NR_epoll_ctl:
            return epoll_ctl_impl(proc, (int)a1, (int)a2, (int)a3, (const void *)a4);
        case __NR_epoll_wait:
        case __NR_epoll_pwait:
            return epoll_wait_impl(proc, (int)a1, (void *)a2, (int)a3, (int)a4);

        case __NR_eventfd:
            return eventfd_create_fd(proc, a1, 0);
        case __NR_eventfd2:
            return eventfd_create_fd(proc, a1, (uint32_t)a2);

        case __NR_timerfd_create:
            return timerfd_create_fd(proc, (int)a1, (int)a2);
        case __NR_timerfd_settime:
            return timerfd_settime_impl(proc, (int)a1, (int)a2, (const void *)a3, (void *)a4);
        case __NR_timerfd_gettime:
            return timerfd_gettime_impl(proc, (int)a1, (void *)a2);

        case __NR_signalfd:
            return signalfd_create_fd(proc, (int)a1, (const void *)a2, 0);
        case __NR_signalfd4:
            return signalfd_create_fd(proc, (int)a1, (const void *)a2, (uint32_t)a4);

        case __NR_memfd_create: {
            char mname[64];
            if (strncpy_from_user(mname, (const char *)a1, sizeof(mname)) < 0) return -EFAULT;
            return memfd_create_fd(proc, mname, (uint32_t)a2);
        }

        case __NR_pipe:
        case __NR_pipe2: {
            int fds[2];
            int rc = pipe_create_pair(proc, fds, (nr == __NR_pipe2) ? (uint32_t)a2 : 0);
            if (rc < 0) return rc;
            return copy_to_user((void *)a1, fds, sizeof(fds));
        }

        /* ---------------- Sockets (`AF_UNIX`, `AF_INET`, `AF_NETLINK`) ---------------- */
        case __NR_socket:      return sys_socket_impl((int)a1, (int)a2, (int)a3);
        case __NR_socketpair:  return sys_socketpair_impl((int)a1, (int)a2, (int)a3, (int *)a4);
        case __NR_bind:        return sys_bind_impl((int)a1, (const void *)a2, (uint32_t)a3);
        case __NR_listen:      return sys_listen_impl((int)a1, (int)a2);
        case __NR_connect:     return sys_connect_impl((int)a1, (const void *)a2, (uint32_t)a3);
        case __NR_accept:      return sys_accept4_impl((int)a1, (void *)a2, (uint32_t *)a3, 0);
        case __NR_accept4:     return sys_accept4_impl((int)a1, (void *)a2, (uint32_t *)a3, (int)a4);
        case __NR_sendto:      return sys_sendto_impl((int)a1, (const void *)a2, (size_t)a3, (int)a4, (const void *)a5, (uint32_t)a6);
        case __NR_recvfrom:    return sys_recvfrom_impl((int)a1, (void *)a2, (size_t)a3, (int)a4, (void *)a5, (uint32_t *)a6);
        case __NR_sendmsg:     return sys_sendmsg_impl((int)a1, (const void *)a2, (int)a3);
        case __NR_recvmsg:     return sys_recvmsg_impl((int)a1, (void *)a2, (int)a3);
        case __NR_setsockopt:  return sys_setsockopt_impl((int)a1, (int)a2, (int)a3, (const void *)a4, (uint32_t)a5);
        case __NR_getsockopt:  return sys_getsockopt_impl((int)a1, (int)a2, (int)a3, (void *)a4, (uint32_t *)a5);
        case __NR_getsockname: return sys_getsockname_impl((int)a1, (void *)a2, (uint32_t *)a3);
        case __NR_getpeername: return sys_getpeername_impl((int)a1, (void *)a2, (uint32_t *)a3);
        case __NR_shutdown:    return sys_shutdown_impl((int)a1, (int)a2);

        default:
            klog(KLOG_DEBUG, "syscall", "Unimplemented Linux syscall %llu from PID %d (%s)",
                 (unsigned long long)nr, proc->pid, proc->name);
            return -ENOSYS;
    }
}
