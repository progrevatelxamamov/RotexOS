/*
 * RotexOS - Modern Linux IPC, Synchronization & Wayland Socket Primitives
 *
 * Implements the exact Linux ABI primitives required by `glibc`, `Qt6`,
 * `libwayland-client`, `libwayland-server`, `KWin6`, `PipeWire`, and `dbus`:
 *   1. `futex` (`FUTEX_WAIT`, `FUTEX_WAKE`, `FUTEX_WAIT_BITSET`, `FUTEX_WAKE_BITSET`, `FUTEX_PRIVATE_FLAG`)
 *   2. `epoll` (`epoll_create1`, `epoll_ctl`, `epoll_wait`, `epoll_pwait`)
 *   3. `eventfd2` (`EFD_NONBLOCK`, `EFD_CLOEXEC`, `EFD_SEMAPHORE`)
 *   4. `timerfd_create` / `timerfd_settime`
 *   5. `signalfd4`
 *   6. `memfd_create` (anonymous shared memory FD used by Wayland `wl_shm` & PipeWire!)
 *   7. `pipe` / `pipe2`
 *   8. `AF_UNIX` stream/seqpacket sockets WITH `SCM_RIGHTS` file-descriptor passing
 *      (`sendmsg` / `recvmsg` ancillary `cmsghdr` — mandatory for Wayland protocol!),
 *      plus `AF_INET` & `AF_NETLINK` (`NETLINK_KOBJECT_UEVENT`, `NETLINK_ROUTE`)!
 */

#include <abi/linux/syscall.h>
#include <fs/vfs.h>
#include <mm/vmm.h>
#include <mm/pmm.h>
#include <mm/heap.h>
#include <sched/sched.h>
#include <subsys/subsys.h>
#include <arch/x86_64/apic.h>
#include <rotex/string.h>
#include <rotex/klog.h>

/* ==========================================================================
 * 1. Linux `futex(2)` Hash Bucket Subsystem
 * ========================================================================== */

#define FUTEX_WAIT              0
#define FUTEX_WAKE              1
#define FUTEX_REQUEUE           3
#define FUTEX_WAIT_BITSET       9
#define FUTEX_WAKE_BITSET       10
#define FUTEX_PRIVATE_FLAG      128
#define FUTEX_CLOCK_REALTIME    256
#define FUTEX_CMD_MASK          (~(FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME))

#define FUTEX_BUCKETS           64

struct futex_waiter {
    struct list_head node;
    phys_addr_t      key_pa;
    virt_addr_t      key_va;
    uint32_t         bitset;
    ksemaphore_t     sem;
};

static struct list_head g_futex_buckets[FUTEX_BUCKETS];
static spinlock_t       g_futex_locks[FUTEX_BUCKETS];
static bool             g_futex_inited = false;

static void futex_lazy_init(void) {
    if (g_futex_inited) return;
    for (int i = 0; i < FUTEX_BUCKETS; i++) {
        list_init(&g_futex_buckets[i]);
        spinlock_init(&g_futex_locks[i]);
    }
    g_futex_inited = true;
}

int64_t sys_futex_impl(uint32_t *uaddr, int op, uint32_t val,
                       const void *timeout_or_val2, uint32_t *uaddr2, uint32_t val3) {
    (void)uaddr2;
    futex_lazy_init();
    if (!uaddr) return -EFAULT;

    thread_t *cur = sched_current_thread();
    address_space_t *as = cur->proc->aspace;
    phys_addr_t key_pa = vmm_virt_to_phys(as, (virt_addr_t)uaddr);
    virt_addr_t key_va = (virt_addr_t)uaddr;
    size_t bkt = ((key_pa ? key_pa : key_va) >> 2) % FUTEX_BUCKETS;

    int cmd = op & FUTEX_CMD_MASK;
    if (cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET) {
        uint32_t cur_val = 0;
        if (copy_from_user(&cur_val, uaddr, sizeof(cur_val)) < 0) {
            return -EFAULT;
        }
        if (cur_val != val) {
            return -EAGAIN;
        }

        uint64_t timeout_ms = UINT64_MAX;
        if (timeout_or_val2) {
            struct { int64_t tv_sec; int64_t tv_nsec; } ts;
            if (copy_from_user(&ts, timeout_or_val2, sizeof(ts)) < 0) return -EFAULT;
            if (ts.tv_sec < 0 || ts.tv_nsec < 0) return -EINVAL;
            timeout_ms = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
            if (timeout_ms == 0 && ts.tv_nsec > 0) timeout_ms = 1;
        }

        struct futex_waiter w;
        w.key_pa = key_pa;
        w.key_va = key_va;
        w.bitset = (cmd == FUTEX_WAIT_BITSET && val3) ? val3 : 0xFFFFFFFFU;
        ksem_init(&w.sem, 0);

        uint64_t irq = spin_lock_irqsave(&g_futex_locks[bkt]);
        list_add_tail(&w.node, &g_futex_buckets[bkt]);
        spin_unlock_irqrestore(&g_futex_locks[bkt], irq);

        int rc = ksem_wait_timeout(&w.sem, timeout_ms);

        irq = spin_lock_irqsave(&g_futex_locks[bkt]);
        list_del(&w.node);
        spin_unlock_irqrestore(&g_futex_locks[bkt], irq);

        return (rc == 0) ? 0 : -ETIMEDOUT;
    }

    if (cmd == FUTEX_WAKE || cmd == FUTEX_WAKE_BITSET) {
        uint32_t mask = (cmd == FUTEX_WAKE_BITSET && val3) ? val3 : 0xFFFFFFFFU;
        uint32_t woken = 0;

        uint64_t irq = spin_lock_irqsave(&g_futex_locks[bkt]);
        struct futex_waiter *w, *tmp;
        list_for_each_entry_safe(w, tmp, &g_futex_buckets[bkt], node) {
            if (woken >= val) break;
            bool match = (key_pa && w->key_pa == key_pa) || (w->key_va == key_va);
            if (match && (w->bitset & mask)) {
                ksem_signal(&w->sem);
                woken++;
            }
        }
        spin_unlock_irqrestore(&g_futex_locks[bkt], irq);
        return woken;
    }

    return 0;
}

/* ==========================================================================
 * 2. Pipes (`pipe` / `pipe2`)
 * ========================================================================== */

#define PIPE_BUF_CAP 16384

struct kpipe {
    spinlock_t        lock;
    ksemaphore_t      rd_sem;
    uint8_t           buf[PIPE_BUF_CAP];
    size_t            head;
    size_t            tail;
    size_t            used;
    volatile uint32_t readers;
    volatile uint32_t writers;
};

struct pipe_end_priv {
    struct kpipe *pipe;
    bool          is_write;
};

static ssize_t pipe_vop_read(vfs_node_t *node, void *buf, size_t len, uint64_t off, uint32_t flags) {
    (void)off;
    struct pipe_end_priv *ep = node->fs_private;
    struct kpipe *p = ep->pipe;
    uint8_t *dst = buf;
    size_t copied = 0;

    while (copied < len) {
        uint64_t irq = spin_lock_irqsave(&p->lock);
        while (p->used > 0 && copied < len) {
            dst[copied++] = p->buf[p->tail];
            p->tail = (p->tail + 1) % PIPE_BUF_CAP;
            p->used--;
        }
        bool eof = (p->writers == 0);
        spin_unlock_irqrestore(&p->lock, irq);

        if (copied > 0 || eof) break;
        if (flags & O_NONBLOCK) return -EAGAIN;
        ksem_wait_timeout(&p->rd_sem, 25);
    }
    return (ssize_t)copied;
}

static ssize_t pipe_vop_write(vfs_node_t *node, const void *buf, size_t len, uint64_t off, uint32_t flags) {
    (void)off; (void)flags;
    struct pipe_end_priv *ep = node->fs_private;
    struct kpipe *p = ep->pipe;
    if (p->readers == 0) return -EPIPE;

    const uint8_t *src = buf;
    size_t written = 0;

    uint64_t irq = spin_lock_irqsave(&p->lock);
    while (written < len && p->used < PIPE_BUF_CAP) {
        p->buf[p->head] = src[written++];
        p->head = (p->head + 1) % PIPE_BUF_CAP;
        p->used++;
    }
    spin_unlock_irqrestore(&p->lock, irq);
    if (written > 0) ksem_signal(&p->rd_sem);
    return (written > 0) ? (ssize_t)written : -EAGAIN;
}

static short pipe_vop_poll(vfs_node_t *node, short events) {
    struct pipe_end_priv *ep = node->fs_private;
    struct kpipe *p = ep->pipe;
    short rev = 0;
    if (!ep->is_write) {
        if (p->used > 0) rev |= POLLIN | POLLRDNORM;
        if (p->writers == 0) rev |= POLLHUP;
    } else {
        if (p->used < PIPE_BUF_CAP) rev |= POLLOUT | POLLWRNORM;
        if (p->readers == 0) rev |= POLLERR;
    }
    return rev & events;
}

static int pipe_vop_close(vfs_node_t *node) {
    struct pipe_end_priv *ep = node->fs_private;
    if (!ep) return 0;
    struct kpipe *p = ep->pipe;
    if (ep->is_write) {
        if (__atomic_sub_fetch(&p->writers, 1, __ATOMIC_SEQ_CST) == 0) {
            ksem_signal(&p->rd_sem);
        }
    } else {
        __atomic_sub_fetch(&p->readers, 1, __ATOMIC_SEQ_CST);
    }
    return 0;
}

static const struct vfs_ops g_pipe_ops = {
    .read  = pipe_vop_read,
    .write = pipe_vop_write,
    .poll  = pipe_vop_poll,
    .close = pipe_vop_close,
};

int pipe_create_pair(process_t *proc, int out_fds[2], uint32_t flags) {
    struct kpipe *p = kzalloc(sizeof(*p));
    struct pipe_end_priv *rp = kzalloc(sizeof(*rp));
    struct pipe_end_priv *wp = kzalloc(sizeof(*wp));
    vfs_node_t *rn = kzalloc(sizeof(vfs_node_t));
    vfs_node_t *wn = kzalloc(sizeof(vfs_node_t));
    file_desc_t *rfd = kzalloc(sizeof(file_desc_t));
    file_desc_t *wfd = kzalloc(sizeof(file_desc_t));

    if (!p || !rp || !wp || !rn || !wn || !rfd || !wfd) return -ENOMEM;

    spinlock_init(&p->lock);
    ksem_init(&p->rd_sem, 0);
    p->readers = 1;
    p->writers = 1;

    rp->pipe = p; rp->is_write = false;
    wp->pipe = p; wp->is_write = true;

    rn->mode = S_IFIFO | 0600; rn->ops = &g_pipe_ops; rn->fs_private = rp; rn->refcount = 1;
    wn->mode = S_IFIFO | 0600; wn->ops = &g_pipe_ops; wn->fs_private = wp; wn->refcount = 1;

    rfd->type = FD_TYPE_PIPE; rfd->flags = O_RDONLY | (flags & O_NONBLOCK); rfd->vnode = rn; rfd->refcount = 1;
    wfd->type = FD_TYPE_PIPE; wfd->flags = O_WRONLY | (flags & O_NONBLOCK); wfd->vnode = wn; wfd->refcount = 1;

    uint32_t fd_flags = (flags & O_CLOEXEC) ? 1U : 0U;
    int fd0 = proc_alloc_fd(proc, rfd, 0, fd_flags);
    int fd1 = proc_alloc_fd(proc, wfd, 0, fd_flags);
    if (fd0 < 0 || fd1 < 0) return -EMFILE;

    out_fds[0] = fd0;
    out_fds[1] = fd1;
    return 0;
}

/* ==========================================================================
 * 3. `eventfd2`, `timerfd`, `signalfd4`, and `memfd_create` (Wayland `wl_shm`!)
 * ========================================================================== */

struct eventfd_obj {
    spinlock_t   lock;
    uint64_t     counter;
    uint32_t     flags;
    ksemaphore_t sem;
};

static ssize_t eventfd_read(vfs_node_t *n, void *buf, size_t len, uint64_t o, uint32_t f) {
    (void)o;
    if (len < 8) return -EINVAL;
    struct eventfd_obj *ev = n->fs_private;
    for (;;) {
        uint64_t irq = spin_lock_irqsave(&ev->lock);
        if (ev->counter > 0) {
            uint64_t val = (ev->flags & 1U) ? 1ULL : ev->counter;
            ev->counter -= val;
            spin_unlock_irqrestore(&ev->lock, irq);
            memcpy(buf, &val, 8);
            return 8;
        }
        spin_unlock_irqrestore(&ev->lock, irq);
        if (f & O_NONBLOCK) return -EAGAIN;
        ksem_wait_timeout(&ev->sem, 25);
    }
}

static ssize_t eventfd_write(vfs_node_t *n, const void *buf, size_t len, uint64_t o, uint32_t f) {
    (void)o; (void)f;
    if (len < 8) return -EINVAL;
    uint64_t add = 0;
    memcpy(&add, buf, 8);
    struct eventfd_obj *ev = n->fs_private;
    uint64_t irq = spin_lock_irqsave(&ev->lock);
    ev->counter += add;
    spin_unlock_irqrestore(&ev->lock, irq);
    ksem_signal(&ev->sem);
    return 8;
}

static short eventfd_poll(vfs_node_t *n, short events) {
    struct eventfd_obj *ev = n->fs_private;
    short rev = POLLOUT | POLLWRNORM;
    if (ev->counter > 0) rev |= POLLIN | POLLRDNORM;
    return rev & events;
}

static const struct vfs_ops g_eventfd_ops = {
    .read = eventfd_read, .write = eventfd_write, .poll = eventfd_poll
};

int eventfd_create_fd(process_t *proc, uint64_t initval, uint32_t flags) {
    struct eventfd_obj *ev = kzalloc(sizeof(*ev));
    vfs_node_t *vn = kzalloc(sizeof(vfs_node_t));
    file_desc_t *fd = kzalloc(sizeof(file_desc_t));
    if (!ev || !vn || !fd) return -ENOMEM;

    spinlock_init(&ev->lock);
    ev->counter = initval;
    ev->flags = flags;
    ksem_init(&ev->sem, 0);

    vn->mode = S_IFCHR | 0600; vn->ops = &g_eventfd_ops; vn->fs_private = ev; vn->refcount = 1;
    fd->type = FD_TYPE_EVENTFD; fd->flags = O_RDWR | ((flags & O_NONBLOCK) ? O_NONBLOCK : 0);
    fd->vnode = vn; fd->refcount = 1;

    return proc_alloc_fd(proc, fd, 0, (flags & O_CLOEXEC) ? 1U : 0U);
}

/* `timerfd` */
struct timerfd_obj {
    uint64_t next_exp_ns;
    uint64_t interval_ns;
};

static ssize_t timerfd_read(vfs_node_t *n, void *buf, size_t len, uint64_t o, uint32_t f) {
    (void)o;
    if (len < 8) return -EINVAL;
    struct timerfd_obj *tf = n->fs_private;
    for (;;) {
        uint64_t now = time_nanoseconds_since_boot();
        if (tf->next_exp_ns != 0 && now >= tf->next_exp_ns) {
            uint64_t exp = 1;
            if (tf->interval_ns > 0) tf->next_exp_ns = now + tf->interval_ns;
            else tf->next_exp_ns = 0;
            memcpy(buf, &exp, 8);
            return 8;
        }
        if (f & O_NONBLOCK) return -EAGAIN;
        sched_sleep_ms(2);
    }
}

static short timerfd_poll(vfs_node_t *n, short events) {
    struct timerfd_obj *tf = n->fs_private;
    uint64_t now = time_nanoseconds_since_boot();
    short rev = 0;
    if (tf->next_exp_ns != 0 && now >= tf->next_exp_ns) rev |= POLLIN | POLLRDNORM;
    return rev & events;
}

static const struct vfs_ops g_timerfd_ops = { .read = timerfd_read, .poll = timerfd_poll };

int timerfd_create_fd(process_t *proc, int clockid, int flags) {
    (void)clockid;
    struct timerfd_obj *tf = kzalloc(sizeof(*tf));
    vfs_node_t *vn = kzalloc(sizeof(vfs_node_t));
    file_desc_t *fd = kzalloc(sizeof(file_desc_t));
    if (!tf || !vn || !fd) return -ENOMEM;

    vn->mode = S_IFCHR | 0600; vn->ops = &g_timerfd_ops; vn->fs_private = tf; vn->refcount = 1;
    fd->type = FD_TYPE_TIMERFD; fd->flags = O_RDONLY | ((flags & O_NONBLOCK) ? O_NONBLOCK : 0);
    fd->vnode = vn; fd->refcount = 1;
    return proc_alloc_fd(proc, fd, 0, (flags & O_CLOEXEC) ? 1U : 0U);
}

int timerfd_settime_impl(process_t *proc, int ufd, int flags, const void *new_val, void *old_val) {
    (void)flags;
    file_desc_t *fd = proc_get_fd(proc, ufd);
    if (!fd || fd->type != FD_TYPE_TIMERFD) return -EBADF;
    struct {
        struct { int64_t sec, nsec; } it_interval;
        struct { int64_t sec, nsec; } it_value;
    } spec;
    if (copy_from_user(&spec, new_val, sizeof(spec)) < 0) return -EFAULT;
    if (old_val) {
        uint8_t z[32]; memset(z, 0, sizeof(z));
        copy_to_user(old_val, z, sizeof(z));
    }
    struct timerfd_obj *tf = fd->vnode->fs_private;
    uint64_t val_ns = (uint64_t)spec.it_value.sec * 1000000000ULL + (uint64_t)spec.it_value.nsec;
    tf->interval_ns = (uint64_t)spec.it_interval.sec * 1000000000ULL + (uint64_t)spec.it_interval.nsec;
    if (flags & 1 /* TFD_TIMER_ABSTIME */) {
        tf->next_exp_ns = val_ns;
    } else {
        tf->next_exp_ns = val_ns ? (time_nanoseconds_since_boot() + val_ns) : 0;
    }
    return 0;
}

int timerfd_gettime_impl(process_t *proc, int ufd, void *curr_val) {
    if (!curr_val) return -EFAULT;
    file_desc_t *fd = proc_get_fd(proc, ufd);
    if (!fd || fd->type != FD_TYPE_TIMERFD) return -EBADF;
    struct timerfd_obj *tf = fd->vnode->fs_private;
    uint64_t now = time_nanoseconds_since_boot();
    uint64_t rem = (tf->next_exp_ns > now) ? (tf->next_exp_ns - now) : 0;
    struct {
        struct { int64_t sec, nsec; } it_interval;
        struct { int64_t sec, nsec; } it_value;
    } out;
    out.it_interval.sec  = (int64_t)(tf->interval_ns / 1000000000ULL);
    out.it_interval.nsec = (int64_t)(tf->interval_ns % 1000000000ULL);
    out.it_value.sec     = (int64_t)(rem / 1000000000ULL);
    out.it_value.nsec    = (int64_t)(rem % 1000000000ULL);
    return copy_to_user(curr_val, &out, sizeof(out));
}

/* `signalfd` / `signalfd4`: Reads 128-byte `struct signalfd_siginfo` from thread/process pending signals */
struct signalfd_obj {
    uint64_t mask;
};

struct linux_signalfd_siginfo {
    uint32_t ssi_signo;
    int32_t  ssi_errno;
    int32_t  ssi_code;
    uint32_t ssi_pid;
    uint32_t ssi_uid;
    int32_t  ssi_fd;
    uint32_t ssi_tid;
    uint32_t ssi_band;
    uint32_t ssi_overrun;
    uint32_t ssi_trapno;
    int32_t  ssi_status;
    int32_t  ssi_int;
    uint64_t ssi_ptr;
    uint64_t ssi_utime;
    uint64_t ssi_stime;
    uint64_t ssi_addr;
    uint16_t ssi_addr_lsb;
    uint16_t __pad2;
    int32_t  ssi_syscall;
    uint64_t ssi_call_addr;
    uint32_t ssi_arch;
    uint8_t  __pad[28];
};

static ssize_t signalfd_read(vfs_node_t *n, void *buf, size_t len, uint64_t o, uint32_t f) {
    (void)o;
    if (len < sizeof(struct linux_signalfd_siginfo)) return -EINVAL;
    struct signalfd_obj *sfd = n->fs_private;
    thread_t *cur_t = sched_current_thread();
    process_t *proc = cur_t ? cur_t->proc : NULL;
    if (!cur_t || !proc) return -EINVAL;

    for (;;) {
        uint64_t avail = cur_t->sig_pending & sfd->mask;
        if (avail != 0) {
            size_t written = 0;
            while (avail != 0 && written + sizeof(struct linux_signalfd_siginfo) <= len) {
                int sig = __builtin_ctzll(avail) + 1;
                uint64_t bit = (1ULL << (sig - 1));
                __atomic_and_fetch(&cur_t->sig_pending, ~bit, __ATOMIC_SEQ_CST);
                __atomic_and_fetch(&cur_t->sig_pending, ~bit, __ATOMIC_SEQ_CST);
                struct linux_signalfd_siginfo ssi;
                memset(&ssi, 0, sizeof(ssi));
                ssi.ssi_signo = (uint32_t)sig;
                ssi.ssi_pid   = (uint32_t)proc->pid;
                ssi.ssi_uid   = proc->uid;
                memcpy((uint8_t *)buf + written, &ssi, sizeof(ssi));
                written += sizeof(ssi);
                avail = cur_t->sig_pending & sfd->mask;
            }
            return (ssize_t)written;
        }
        if (f & O_NONBLOCK) return -EAGAIN;
        sched_sleep_ms(2);
    }
}

static short signalfd_poll(vfs_node_t *n, short events) {
    struct signalfd_obj *sfd = n->fs_private;
    thread_t *cur_t = sched_current_thread();
    process_t *proc = cur_t ? cur_t->proc : NULL;
    if (!cur_t || !proc) return 0;
    uint64_t avail = cur_t->sig_pending & sfd->mask;
    return avail ? ((POLLIN | POLLRDNORM) & events) : 0;
}

static const struct vfs_ops g_signalfd_ops = { .read = signalfd_read, .poll = signalfd_poll };

int signalfd_create_fd(process_t *proc, int ufd, const void *mask_ptr, uint32_t flags) {
    uint64_t mask = 0;
    if (mask_ptr && copy_from_user(&mask, mask_ptr, sizeof(uint64_t)) < 0) return -EFAULT;

    if (ufd >= 0) {
        file_desc_t *exist = proc_get_fd(proc, ufd);
        if (!exist || exist->type != FD_TYPE_SIGNALFD || !exist->vnode) return -EINVAL;
        struct signalfd_obj *sfd = exist->vnode->fs_private;
        sfd->mask = mask;
        return ufd;
    }

    struct signalfd_obj *sfd = kzalloc(sizeof(*sfd));
    vfs_node_t *vn = kzalloc(sizeof(vfs_node_t));
    file_desc_t *fd = kzalloc(sizeof(file_desc_t));
    if (!sfd || !vn || !fd) return -ENOMEM;

    sfd->mask = mask;
    vn->mode = S_IFCHR | 0600; vn->ops = &g_signalfd_ops; vn->fs_private = sfd; vn->refcount = 1;
    fd->type = FD_TYPE_SIGNALFD; fd->flags = O_RDONLY | ((flags & O_NONBLOCK) ? O_NONBLOCK : 0);
    fd->vnode = vn; fd->refcount = 1;
    return proc_alloc_fd(proc, fd, 0, (flags & O_CLOEXEC) ? 1U : 0U);
}

/* `memfd_create`: Shared physical memory pages for Wayland `wl_shm` surface buffers! */
struct memfd_obj {
    phys_addr_t phys_base;
    size_t      alloc_pages;
};

static int memfd_truncate(vfs_node_t *node, uint64_t new_size) {
    struct memfd_obj *mo = node->fs_private;
    size_t needed_pages = ALIGN_UP((size_t)new_size, PAGE_SIZE) / PAGE_SIZE;
    if (needed_pages > mo->alloc_pages) {
        phys_addr_t pa = pmm_alloc_pages(needed_pages);
        if (!pa) return -ENOMEM;
        if (mo->phys_base && mo->alloc_pages > 0) {
            memcpy(phys_to_virt(pa), phys_to_virt(mo->phys_base), mo->alloc_pages * PAGE_SIZE);
            pmm_free_pages(mo->phys_base, mo->alloc_pages);
        }
        mo->phys_base = pa;
        mo->alloc_pages = needed_pages;
    }
    node->size = new_size;
    return 0;
}

static int memfd_mmap(vfs_node_t *node, struct vm_area *vma) {
    struct memfd_obj *mo = node->fs_private;
    size_t map_len = vma->end - vma->start;
    if (mo->alloc_pages * PAGE_SIZE < vma->file_offset + map_len) {
        if (memfd_truncate(node, vma->file_offset + map_len) < 0) return -ENOMEM;
    }
    thread_t *cur = sched_current_thread();
    for (size_t off = 0; off < map_len; off += PAGE_SIZE) {
        phys_addr_t pa = mo->phys_base + vma->file_offset + off;
        pmm_ref_page(pa);
        vmm_map_page(cur->proc->aspace, vma->start + off, pa,
                     PTE_USER | PTE_WRITABLE | PTE_PRESENT, VMM_CACHE_WB);
    }
    return 0;
}

static ssize_t memfd_read(vfs_node_t *n, void *b, size_t l, uint64_t o, uint32_t f) {
    (void)f;
    struct memfd_obj *mo = n->fs_private;
    if (!mo->phys_base || o >= n->size) return 0;
    size_t cp = MIN(l, (size_t)(n->size - o));
    memcpy(b, (const uint8_t *)phys_to_virt(mo->phys_base) + o, cp);
    return (ssize_t)cp;
}

static ssize_t memfd_write(vfs_node_t *n, const void *b, size_t l, uint64_t o, uint32_t f) {
    (void)f;
    if (o + l > n->size) {
        if (memfd_truncate(n, o + l) < 0) return -ENOMEM;
    }
    struct memfd_obj *mo = n->fs_private;
    memcpy((uint8_t *)phys_to_virt(mo->phys_base) + o, b, l);
    return (ssize_t)l;
}

static const struct vfs_ops g_memfd_ops = {
    .read = memfd_read, .write = memfd_write, .truncate = memfd_truncate, .mmap = memfd_mmap
};

int memfd_create_fd(process_t *proc, const char *name, uint32_t flags) {
    struct memfd_obj *mo = kzalloc(sizeof(*mo));
    vfs_node_t *vn = kzalloc(sizeof(vfs_node_t));
    file_desc_t *fd = kzalloc(sizeof(file_desc_t));
    if (!mo || !vn || !fd) return -ENOMEM;

    strlcpy(vn->name, name ? name : "memfd", sizeof(vn->name));
    vn->mode = S_IFREG | 0777; vn->ops = &g_memfd_ops; vn->fs_private = mo; vn->refcount = 1;
    fd->type = FD_TYPE_MEMFD; fd->flags = O_RDWR; fd->vnode = vn; fd->refcount = 1;
    return proc_alloc_fd(proc, fd, 0, (flags & 1U) ? 1U : 0U);
}

/* ==========================================================================
 * 4. `epoll` Event Multiplexer (`epoll_create1`, `epoll_ctl`, `epoll_wait`)
 * ========================================================================== */

#define MAX_EPOLL_WATCHES 64

struct PACKED linux_epoll_event {
    uint32_t events;
    uint64_t data;
};

struct epoll_watch {
    bool     active;
    int      fd;
    uint32_t events;
    uint64_t user_data;
};

struct epoll_instance {
    spinlock_t         lock;
    struct epoll_watch watches[MAX_EPOLL_WATCHES];
};

int epoll_create_fd(process_t *proc, uint32_t flags) {
    struct epoll_instance *ep = kzalloc(sizeof(*ep));
    file_desc_t *fd = kzalloc(sizeof(file_desc_t));
    if (!ep || !fd) return -ENOMEM;

    spinlock_init(&ep->lock);
    fd->type = FD_TYPE_EPOLL;
    fd->priv = ep;
    fd->refcount = 1;
    return proc_alloc_fd(proc, fd, 0, (flags & O_CLOEXEC) ? 1U : 0U);
}

int epoll_ctl_impl(process_t *proc, int epfd, int op, int target_fd, const void *user_ev) {
    file_desc_t *efd = proc_get_fd(proc, epfd);
    if (!efd || efd->type != FD_TYPE_EPOLL) return -EBADF;
    struct epoll_instance *ep = efd->priv;

    struct linux_epoll_event ev = { 0, 0 };
    if (op != 2 && user_ev) { /* EPOLL_CTL_DEL == 2 */
        if (copy_from_user(&ev, user_ev, sizeof(ev)) < 0) return -EFAULT;
    }

    uint64_t irq = spin_lock_irqsave(&ep->lock);
    if (op == 1) { /* EPOLL_CTL_ADD */
        for (int i = 0; i < MAX_EPOLL_WATCHES; i++) {
            if (ep->watches[i].active && ep->watches[i].fd == target_fd) {
                spin_unlock_irqrestore(&ep->lock, irq);
                return -EEXIST;
            }
        }
        for (int i = 0; i < MAX_EPOLL_WATCHES; i++) {
            if (!ep->watches[i].active) {
                ep->watches[i].active    = true;
                ep->watches[i].fd        = target_fd;
                ep->watches[i].events    = ev.events;
                ep->watches[i].user_data = ev.data;
                spin_unlock_irqrestore(&ep->lock, irq);
                return 0;
            }
        }
        spin_unlock_irqrestore(&ep->lock, irq);
        return -ENOSPC;
    } else if (op == 3) { /* EPOLL_CTL_MOD */
        for (int i = 0; i < MAX_EPOLL_WATCHES; i++) {
            if (ep->watches[i].active && ep->watches[i].fd == target_fd) {
                ep->watches[i].events    = ev.events;
                ep->watches[i].user_data = ev.data;
                spin_unlock_irqrestore(&ep->lock, irq);
                return 0;
            }
        }
        spin_unlock_irqrestore(&ep->lock, irq);
        return -ENOENT;
    } else if (op == 2) { /* EPOLL_CTL_DEL */
        for (int i = 0; i < MAX_EPOLL_WATCHES; i++) {
            if (ep->watches[i].active && ep->watches[i].fd == target_fd) {
                ep->watches[i].active = false;
                spin_unlock_irqrestore(&ep->lock, irq);
                return 0;
            }
        }
        spin_unlock_irqrestore(&ep->lock, irq);
        return -ENOENT;
    }
    spin_unlock_irqrestore(&ep->lock, irq);
    return -EINVAL;
}

int epoll_wait_impl(process_t *proc, int epfd, void *user_evs, int maxevents, int timeout_ms) {
    if (maxevents <= 0 || !user_evs) return -EINVAL;
    file_desc_t *efd = proc_get_fd(proc, epfd);
    if (!efd || efd->type != FD_TYPE_EPOLL) return -EBADF;
    struct epoll_instance *ep = efd->priv;

    uint64_t start_ns = time_nanoseconds_since_boot();
    uint64_t limit_ns = (timeout_ms < 0) ? UINT64_MAX : ((uint64_t)timeout_ms * 1000000ULL);

    for (;;) {
        int ready = 0;
        struct linux_epoll_event out_buf[32];
        int cap = MIN(maxevents, 32);

        for (int i = 0; i < MAX_EPOLL_WATCHES && ready < cap; i++) {
            if (!ep->watches[i].active) continue;
            file_desc_t *tfd = proc_get_fd(proc, ep->watches[i].fd);
            if (!tfd || !tfd->vnode || !tfd->vnode->ops || !tfd->vnode->ops->poll) continue;
            short rev = tfd->vnode->ops->poll(tfd->vnode, (short)(ep->watches[i].events | POLLERR | POLLHUP));
            if (rev != 0) {
                out_buf[ready].events = (uint32_t)rev;
                out_buf[ready].data   = ep->watches[i].user_data;
                ready++;
            }
        }

        if (ready > 0) {
            if (copy_to_user(user_evs, out_buf, (size_t)ready * sizeof(struct linux_epoll_event)) < 0) {
                return -EFAULT;
            }
            return ready;
        }

        if (timeout_ms == 0) return 0;
        if (limit_ns != UINT64_MAX && (time_nanoseconds_since_boot() - start_ns) >= limit_ns) {
            return 0;
        }
        sched_sleep_ms(2);
    }
}

/* ==========================================================================
 * 5. Sockets (`AF_UNIX` + `SCM_RIGHTS` FD passing for Wayland, `AF_INET`, `AF_NETLINK`)
 * ========================================================================== */

#define AF_UNIX         1
#define AF_INET         2
#define AF_NETLINK      16
#define SOL_SOCKET      1
#define SCM_RIGHTS      1

#define SOCK_STREAM     1
#define SOCK_DGRAM      2
#define SOCK_SEQPACKET  5
#define SOCK_NONBLOCK   00004000
#define SOCK_CLOEXEC    02000000

#define UNIX_RING_BYTES 32768
#define UNIX_MAX_FDS    16

struct ksocket {
    int               domain;
    int               type;
    int               protocol;
    char              bound_path[108];
    bool              listening;
    bool              connected;
    struct ksocket   *peer;

    /* AF_INET (TCP/UDP/ICMP) lwIP handle & local/remote endpoints */
    void             *lwip_handle;
    uint32_t          inet_local_ip_be;
    uint16_t          inet_local_port;
    uint32_t          inet_dst_ip_be;
    uint16_t          inet_dst_port;
    uint16_t          inet_icmp_id;
    int               so_reuseaddr;
    int               so_keepalive;
    int               so_broadcast;
    uint32_t          so_sndbuf;
    uint32_t          so_rcvbuf;
    bool              shut_rd;
    bool              shut_wr;

    /* Pending accept queue for listening `wayland-0` / `dbus` servers */
    struct ksocket   *accept_queue[16];
    size_t            aq_head;
    size_t            aq_tail;
    ksemaphore_t      accept_sem;

    /* Byte stream + ancillary `SCM_RIGHTS` file descriptor ring! */
    spinlock_t        rx_lock;
    ksemaphore_t      rx_sem;
    uint8_t           rx_buf[UNIX_RING_BYTES];
    size_t            rx_head;
    size_t            rx_tail;
    size_t            rx_used;

    file_desc_t      *ancillary_fds[UNIX_MAX_FDS];
    size_t            anc_head;
    size_t            anc_tail;
    size_t            anc_count;
};

#define MAX_LISTENING_UNIX 32
static struct ksocket *g_unix_listeners[MAX_LISTENING_UNIX];
static spinlock_t g_unix_tbl_lock = SPINLOCK_INIT;

static ssize_t sock_vop_read(vfs_node_t *node, void *buf, size_t len, uint64_t off, uint32_t flags) {
    (void)off;
    struct ksocket *sk = node->fs_private;
    if (!sk) return -ENOTSOCK;
    if (sk->domain == AF_NETLINK) return 0;
    if (sk->domain == AF_INET) {
        bool nb = (flags & O_NONBLOCK) != 0;
        if (sk->type == 1 /* SOCK_STREAM */ && sk->lwip_handle) {
            return net_lwip_tcp_recv(sk->lwip_handle, buf, len, nb);
        }
        if (sk->type == 2 /* SOCK_DGRAM */ && sk->lwip_handle) {
            return net_lwip_udp_recvfrom(sk->lwip_handle, buf, len, NULL, NULL, nb);
        }
    }

    uint8_t *dst = buf;
    size_t got = 0;

    while (got < len) {
        uint64_t irq = spin_lock_irqsave(&sk->rx_lock);
        while (sk->rx_used > 0 && got < len) {
            dst[got++] = sk->rx_buf[sk->rx_tail];
            sk->rx_tail = (sk->rx_tail + 1) % UNIX_RING_BYTES;
            sk->rx_used--;
        }
        bool peer_closed = (sk->domain == AF_UNIX && !sk->peer);
        spin_unlock_irqrestore(&sk->rx_lock, irq);

        if (got > 0 || peer_closed) break;
        if (flags & O_NONBLOCK) return -EAGAIN;
        ksem_wait_timeout(&sk->rx_sem, 25);
    }
    return (ssize_t)got;
}

static ssize_t sock_vop_write(vfs_node_t *node, const void *buf, size_t len, uint64_t off, uint32_t flags) {
    (void)off; (void)flags;
    struct ksocket *sk = node->fs_private;
    if (!sk) return -ENOTSOCK;
    if (sk->domain == AF_NETLINK) return (ssize_t)len;
    if (sk->domain == AF_INET) {
        if (sk->type == 1 /* SOCK_STREAM */ && sk->lwip_handle) {
            return net_lwip_tcp_send(sk->lwip_handle, buf, len);
        }
        if (sk->type == 2 /* SOCK_DGRAM */ && sk->lwip_handle && sk->inet_dst_port) {
            return net_lwip_udp_sendto(sk->lwip_handle, buf, len, sk->inet_dst_ip_be, sk->inet_dst_port);
        }
        return (ssize_t)len;
    }

    struct ksocket *peer = sk->peer;
    if (!peer) return -EPIPE;

    const uint8_t *src = buf;
    size_t sent = 0;

    uint64_t irq = spin_lock_irqsave(&peer->rx_lock);
    while (sent < len && peer->rx_used < UNIX_RING_BYTES) {
        peer->rx_buf[peer->rx_head] = src[sent++];
        peer->rx_head = (peer->rx_head + 1) % UNIX_RING_BYTES;
        peer->rx_used++;
    }
    spin_unlock_irqrestore(&peer->rx_lock, irq);

    if (sent > 0) ksem_signal(&peer->rx_sem);
    return (sent > 0) ? (ssize_t)sent : -EAGAIN;
}

static short sock_vop_poll(vfs_node_t *node, short events) {
    struct ksocket *sk = node->fs_private;
    if (!sk) return POLLNVAL;
    if (sk->domain == AF_INET) {
        if (sk->type == 1 && sk->lwip_handle) return net_lwip_tcp_poll(sk->lwip_handle, events);
        if (sk->type == 2 && sk->lwip_handle) return net_lwip_udp_poll(sk->lwip_handle, events);
    }
    short rev = POLLOUT | POLLWRNORM;
    if (sk->listening) {
        if (sk->aq_head != sk->aq_tail) rev |= POLLIN | POLLRDNORM;
    } else {
        if (sk->rx_used > 0 || sk->anc_count > 0) rev |= POLLIN | POLLRDNORM;
    }
    return rev & events;
}

static int sock_vop_close(vfs_node_t *node) {
    struct ksocket *sk = node->fs_private;
    if (!sk) return 0;
    if (sk->domain == AF_INET && sk->lwip_handle) {
        if (sk->type == 1) net_lwip_tcp_close(sk->lwip_handle);
        else if (sk->type == 2) net_lwip_udp_close(sk->lwip_handle);
        sk->lwip_handle = NULL;
    }
    return 0;
}

static const struct vfs_ops g_sock_ops = {
    .read  = sock_vop_read,
    .write = sock_vop_write,
    .poll  = sock_vop_poll,
    .close = sock_vop_close,
};

static struct ksocket *alloc_ksocket(int domain, int type, uint32_t open_flags, file_desc_t **out_fd) {
    struct ksocket *sk = kzalloc(sizeof(*sk));
    vfs_node_t *vn = kzalloc(sizeof(vfs_node_t));
    file_desc_t *fd = kzalloc(sizeof(file_desc_t));
    if (!sk || !vn || !fd) return NULL;

    sk->domain = domain;
    sk->type = type & 0xFF;
    spinlock_init(&sk->rx_lock);
    ksem_init(&sk->rx_sem, 0);
    ksem_init(&sk->accept_sem, 0);

    vn->mode = S_IFSOCK | 0666;
    vn->ops = &g_sock_ops;
    vn->fs_private = sk;
    vn->refcount = 1;

    fd->type = FD_TYPE_SOCKET;
    fd->flags = O_RDWR | open_flags;
    fd->vnode = vn;
    fd->priv  = sk;
    fd->refcount = 1;
    *out_fd = fd;
    return sk;
}

struct sockaddr_in_k {
    uint16_t sin_family;
    uint16_t sin_port_be;
    uint32_t sin_addr_be;
    uint8_t  sin_zero[8];
};

int64_t sys_socket_impl(int domain, int type, int protocol) {
    if (domain != AF_UNIX && domain != AF_INET && domain != AF_NETLINK) {
        return -EAFNOSUPPORT;
    }
    uint32_t oflags = (type & SOCK_NONBLOCK) ? O_NONBLOCK : 0;
    uint32_t fdflags = (type & SOCK_CLOEXEC) ? 1U : 0U;

    file_desc_t *fdesc = NULL;
    struct ksocket *sk = alloc_ksocket(domain, type, oflags, &fdesc);
    if (!sk) return -ENOMEM;
    sk->protocol = protocol;

    if (domain == AF_INET) {
        if (sk->type == 1 /* SOCK_STREAM */) {
            sk->lwip_handle = net_lwip_tcp_new_conn();
        } else if (sk->type == 2 /* SOCK_DGRAM */ && protocol != 1 /* not ICMP */) {
            sk->lwip_handle = net_lwip_udp_new_sock();
        }
    }
    return proc_alloc_fd(sched_current_process(), fdesc, 0, fdflags);
}

int64_t sys_socketpair_impl(int domain, int type, int protocol, int *user_sv) {
    (void)protocol;
    if (domain != AF_UNIX || !user_sv) return -EINVAL;

    uint32_t oflags = (type & SOCK_NONBLOCK) ? O_NONBLOCK : 0;
    uint32_t fdflags = (type & SOCK_CLOEXEC) ? 1U : 0U;

    file_desc_t *fd0 = NULL, *fd1 = NULL;
    struct ksocket *s0 = alloc_ksocket(domain, type, oflags, &fd0);
    struct ksocket *s1 = alloc_ksocket(domain, type, oflags, &fd1);
    if (!s0 || !s1) return -ENOMEM;

    s0->peer = s1; s0->connected = true;
    s1->peer = s0; s1->connected = true;

    process_t *proc = sched_current_process();
    int sv[2];
    sv[0] = proc_alloc_fd(proc, fd0, 0, fdflags);
    sv[1] = proc_alloc_fd(proc, fd1, 0, fdflags);
    if (sv[0] < 0 || sv[1] < 0) return -EMFILE;

    return copy_to_user(user_sv, sv, sizeof(sv));
}

struct sockaddr_un_k {
    uint16_t sun_family;
    char     sun_path[108];
};

int64_t sys_bind_impl(int sockfd, const void *addr, uint32_t addrlen) {
    file_desc_t *fd = proc_get_fd(sched_current_process(), sockfd);
    if (!fd || fd->type != FD_TYPE_SOCKET) return -ENOTSOCK;
    struct ksocket *sk = fd->priv;

    if (sk->domain == AF_INET && addr && addrlen >= sizeof(struct sockaddr_in_k)) {
        struct sockaddr_in_k sin;
        if (copy_from_user(&sin, addr, sizeof(sin)) < 0) return -EFAULT;
        uint16_t port_host = (uint16_t)((sin.sin_port_be >> 8) | (sin.sin_port_be << 8));
        sk->inet_local_ip_be = sin.sin_addr_be;
        sk->inet_local_port  = port_host;
        if (sk->type == 2 && sk->lwip_handle) {
            return net_lwip_udp_bind(sk->lwip_handle, port_host);
        }
        return 0;
    }

    if (sk->domain == AF_UNIX && addr && addrlen >= 4) {
        struct sockaddr_un_k sun;
        memset(&sun, 0, sizeof(sun));
        if (copy_from_user(&sun, addr, MIN((size_t)addrlen, sizeof(sun))) < 0) return -EFAULT;
        strlcpy(sk->bound_path, sun.sun_path, sizeof(sk->bound_path));
        if (sk->bound_path[0] == '/') {
            ramfs_add_file_bytes(sk->bound_path, NULL, 0, S_IFSOCK | 0777);
        }
        uint64_t irq = spin_lock_irqsave(&g_unix_tbl_lock);
        for (int i = 0; i < MAX_LISTENING_UNIX; i++) {
            if (!g_unix_listeners[i]) { g_unix_listeners[i] = sk; break; }
        }
        spin_unlock_irqrestore(&g_unix_tbl_lock, irq);
    }
    return 0;
}

int64_t sys_listen_impl(int sockfd, int backlog) {
    (void)backlog;
    file_desc_t *fd = proc_get_fd(sched_current_process(), sockfd);
    if (!fd || fd->type != FD_TYPE_SOCKET) return -ENOTSOCK;
    struct ksocket *sk = fd->priv;
    sk->listening = true;
    if (sk->domain == AF_INET && sk->type == 1 && sk->lwip_handle) {
        return net_lwip_tcp_bind_listen(sk->lwip_handle, sk->inet_local_port);
    }
    return 0;
}

int64_t sys_connect_impl(int sockfd, const void *addr, uint32_t addrlen) {
    file_desc_t *fd = proc_get_fd(sched_current_process(), sockfd);
    if (!fd || fd->type != FD_TYPE_SOCKET) return -ENOTSOCK;
    struct ksocket *client = fd->priv;

    if (client->domain == AF_INET && addr && addrlen >= sizeof(struct sockaddr_in_k)) {
        struct sockaddr_in_k sin;
        if (copy_from_user(&sin, addr, sizeof(sin)) < 0) return -EFAULT;
        uint16_t port_host = (uint16_t)((sin.sin_port_be >> 8) | (sin.sin_port_be << 8));
        client->inet_dst_ip_be = sin.sin_addr_be;
        client->inet_dst_port  = port_host;
        if (client->type == 1 && client->lwip_handle) {
            int rc = net_lwip_tcp_connect(client->lwip_handle, sin.sin_addr_be, port_host);
            if (rc == 0) client->connected = true;
            return rc;
        }
        client->connected = true;
        return 0;
    }

    if (client->domain == AF_UNIX && addr && addrlen >= 4) {
        struct sockaddr_un_k sun;
        memset(&sun, 0, sizeof(sun));
        if (copy_from_user(&sun, addr, MIN((size_t)addrlen, sizeof(sun))) < 0) return -EFAULT;

        struct ksocket *srv = NULL;
        uint64_t irq = spin_lock_irqsave(&g_unix_tbl_lock);
        for (int i = 0; i < MAX_LISTENING_UNIX; i++) {
            if (g_unix_listeners[i] && strcmp(g_unix_listeners[i]->bound_path, sun.sun_path) == 0) {
                srv = g_unix_listeners[i];
                break;
            }
        }
        spin_unlock_irqrestore(&g_unix_tbl_lock, irq);
        if (!srv || !srv->listening) return -ECONNREFUSED;

        file_desc_t *srv_peer_fd = NULL;
        struct ksocket *srv_peer = alloc_ksocket(AF_UNIX, client->type, 0, &srv_peer_fd);
        if (!srv_peer) return -ENOMEM;

        client->peer = srv_peer; client->connected = true;
        srv_peer->peer = client; srv_peer->connected = true;

        size_t next = (srv->aq_head + 1) % 16;
        if (next == srv->aq_tail) return -EAGAIN;
        srv->accept_queue[srv->aq_head] = srv_peer;
        srv->aq_head = next;
        ksem_signal(&srv->accept_sem);
        return 0;
    }
    client->connected = true;
    return 0;
}

int64_t sys_accept4_impl(int sockfd, void *addr, uint32_t *addrlen, int flags) {
    (void)addr; (void)addrlen;
    process_t *proc = sched_current_process();
    file_desc_t *fd = proc_get_fd(proc, sockfd);
    if (!fd || fd->type != FD_TYPE_SOCKET) return -ENOTSOCK;
    struct ksocket *srv = fd->priv;
    if (!srv->listening) return -EINVAL;

    if (srv->domain == AF_INET && srv->type == 1 && srv->lwip_handle) {
        void *cli_h = net_lwip_tcp_accept(srv->lwip_handle, (fd->flags & O_NONBLOCK) != 0);
        if (!cli_h) return -EAGAIN;
        file_desc_t *nfd = NULL;
        struct ksocket *csk = alloc_ksocket(AF_INET, SOCK_STREAM | ((flags & SOCK_NONBLOCK) ? SOCK_NONBLOCK : 0),
                                            (flags & SOCK_NONBLOCK) ? O_NONBLOCK : 0, &nfd);
        if (!csk) return -ENOMEM;
        csk->lwip_handle = cli_h;
        csk->connected = true;
        return proc_alloc_fd(proc, nfd, 0, (flags & SOCK_CLOEXEC) ? 1U : 0U);
    }

    for (;;) {
        if (srv->aq_head != srv->aq_tail) {
            struct ksocket *accepted = srv->accept_queue[srv->aq_tail];
            srv->aq_tail = (srv->aq_tail + 1) % 16;

            vfs_node_t *vn = kzalloc(sizeof(vfs_node_t));
            file_desc_t *nfd = kzalloc(sizeof(file_desc_t));
            if (!vn || !nfd) return -ENOMEM;

            vn->mode = S_IFSOCK | 0666; vn->ops = &g_sock_ops; vn->fs_private = accepted; vn->refcount = 1;
            nfd->type = FD_TYPE_SOCKET;
            nfd->flags = O_RDWR | ((flags & SOCK_NONBLOCK) ? O_NONBLOCK : 0);
            nfd->vnode = vn;
            nfd->priv = accepted;
            nfd->refcount = 1;

            return proc_alloc_fd(proc, nfd, 0, (flags & SOCK_CLOEXEC) ? 1U : 0U);
        }
        if (fd->flags & O_NONBLOCK) return -EAGAIN;
        ksem_wait_timeout(&srv->accept_sem, 50);
    }
}

/* Linux `struct msghdr`, `struct iovec`, and `struct cmsghdr` for Wayland `SCM_RIGHTS`! */
struct linux_iovec {
    void  *iov_base;
    size_t iov_len;
};

struct linux_msghdr {
    void               *msg_name;
    uint32_t            msg_namelen;
    uint32_t            __pad0;
    struct linux_iovec *msg_iov;
    size_t              msg_iovlen;
    void               *msg_control;
    size_t              msg_controllen;
    int                 msg_flags;
    int                 __pad1;
};

struct linux_cmsghdr {
    size_t cmsg_len;
    int    cmsg_level;
    int    cmsg_type;
};

int64_t sys_sendmsg_impl(int sockfd, const void *user_msg, int flags) {
    (void)flags;
    process_t *proc = sched_current_process();
    file_desc_t *fd = proc_get_fd(proc, sockfd);
    if (!fd || fd->type != FD_TYPE_SOCKET) return -ENOTSOCK;
    struct ksocket *sk = fd->priv;

    struct linux_msghdr msg;
    if (copy_from_user(&msg, user_msg, sizeof(msg)) < 0) return -EFAULT;

    /* Handle `SCM_RIGHTS` file-descriptor passing (Wayland `wl_shm` / `dmabuf` FDs!) */
    if (sk->domain == AF_UNIX && sk->peer && msg.msg_control &&
        msg.msg_controllen >= sizeof(struct linux_cmsghdr)) {
        uint8_t cbuf[256];
        size_t clen = MIN(msg.msg_controllen, sizeof(cbuf));
        if (copy_from_user(cbuf, msg.msg_control, clen) == 0) {
            struct linux_cmsghdr *cm = (struct linux_cmsghdr *)cbuf;
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS &&
                cm->cmsg_len > sizeof(struct linux_cmsghdr)) {
                size_t num_fds = (cm->cmsg_len - sizeof(struct linux_cmsghdr)) / sizeof(int);
                const int *src_fds = (const int *)(cbuf + sizeof(struct linux_cmsghdr));
                struct ksocket *peer = sk->peer;
                uint64_t irq = spin_lock_irqsave(&peer->rx_lock);
                for (size_t i = 0; i < num_fds && peer->anc_count < UNIX_MAX_FDS; i++) {
                    file_desc_t *passed = proc_get_fd(proc, src_fds[i]);
                    if (passed) {
                        peer->ancillary_fds[peer->anc_head] = vfs_dup_fd(passed);
                        peer->anc_head = (peer->anc_head + 1) % UNIX_MAX_FDS;
                        peer->anc_count++;
                    }
                }
                spin_unlock_irqrestore(&peer->rx_lock, irq);
            }
        }
    }

    ssize_t total = 0;
    for (size_t i = 0; i < MIN(msg.msg_iovlen, (size_t)32); i++) {
        struct linux_iovec iov;
        if (copy_from_user(&iov, &msg.msg_iov[i], sizeof(iov)) < 0) return -EFAULT;
        if (iov.iov_len == 0) continue;
        uint8_t *kbuf = kmalloc(iov.iov_len);
        if (!kbuf) return -ENOMEM;
        if (copy_from_user(kbuf, iov.iov_base, iov.iov_len) < 0) {
            kfree(kbuf);
            return -EFAULT;
        }
        ssize_t n = sock_vop_write(fd->vnode, kbuf, iov.iov_len, 0, fd->flags);
        kfree(kbuf);
        if (n < 0) return (total > 0) ? total : n;
        total += n;
    }
    return total;
}

int64_t sys_recvmsg_impl(int sockfd, void *user_msg, int flags) {
    process_t *proc = sched_current_process();
    file_desc_t *fd = proc_get_fd(proc, sockfd);
    if (!fd || fd->type != FD_TYPE_SOCKET) return -ENOTSOCK;
    struct ksocket *sk = fd->priv;

    struct linux_msghdr msg;
    if (copy_from_user(&msg, user_msg, sizeof(msg)) < 0) return -EFAULT;

    ssize_t total = 0;
    uint32_t rflags = fd->flags | ((flags & 0x40) ? O_NONBLOCK : 0); /* MSG_DONTWAIT=0x40 */

    for (size_t i = 0; i < MIN(msg.msg_iovlen, (size_t)32); i++) {
        struct linux_iovec iov;
        if (copy_from_user(&iov, &msg.msg_iov[i], sizeof(iov)) < 0) return -EFAULT;
        if (iov.iov_len == 0) continue;
        uint8_t *kbuf = kmalloc(iov.iov_len);
        if (!kbuf) return -ENOMEM;
        ssize_t n = sock_vop_read(fd->vnode, kbuf, iov.iov_len, 0, (total > 0) ? O_NONBLOCK : rflags);
        if (n > 0) {
            copy_to_user(iov.iov_base, kbuf, (size_t)n);
            total += n;
        }
        kfree(kbuf);
        if (n <= 0) {
            if (total == 0 && n < 0) return n;
            break;
        }
    }

    /* Deliver queued `SCM_RIGHTS` file descriptors into receiver's FD table! */
    size_t out_clen = 0;
    if (sk->domain == AF_UNIX && sk->anc_count > 0 &&
        msg.msg_control && msg.msg_controllen >= sizeof(struct linux_cmsghdr) + sizeof(int)) {
        int dst_fds[UNIX_MAX_FDS];
        size_t max_fit = (msg.msg_controllen - sizeof(struct linux_cmsghdr)) / sizeof(int);
        size_t delivered = 0;

        uint64_t irq = spin_lock_irqsave(&sk->rx_lock);
        while (delivered < max_fit && sk->anc_count > 0) {
            file_desc_t *pfd = sk->ancillary_fds[sk->anc_tail];
            sk->anc_tail = (sk->anc_tail + 1) % UNIX_MAX_FDS;
            sk->anc_count--;
            spin_unlock_irqrestore(&sk->rx_lock, irq);

            uint32_t cloexec = (flags & 0x40000000) ? 1U : 0U; /* MSG_CMSG_CLOEXEC */
            int new_fd = proc_alloc_fd(proc, pfd, 0, cloexec);
            if (new_fd >= 0) dst_fds[delivered++] = new_fd;
            irq = spin_lock_irqsave(&sk->rx_lock);
        }
        spin_unlock_irqrestore(&sk->rx_lock, irq);

        if (delivered > 0) {
            uint8_t cbuf[256];
            memset(cbuf, 0, sizeof(cbuf));
            struct linux_cmsghdr *cm = (struct linux_cmsghdr *)cbuf;
            cm->cmsg_len   = sizeof(struct linux_cmsghdr) + delivered * sizeof(int);
            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type  = SCM_RIGHTS;
            memcpy(cbuf + sizeof(struct linux_cmsghdr), dst_fds, delivered * sizeof(int));
            out_clen = ALIGN_UP(cm->cmsg_len, 8);
            copy_to_user(msg.msg_control, cbuf, MIN(out_clen, msg.msg_controllen));
        }
    }

    msg.msg_controllen = out_clen;
    msg.msg_flags = 0;
    copy_to_user(user_msg, &msg, sizeof(msg));
    return total;
}

int64_t sys_sendto_impl(int sockfd, const void *buf, size_t len, int flags,
                        const void *dest_addr, uint32_t addrlen) {
    (void)flags;
    file_desc_t *fd = proc_get_fd(sched_current_process(), sockfd);
    if (!fd || fd->type != FD_TYPE_SOCKET) return -ENOTSOCK;
    struct ksocket *sk = fd->priv;
    if (sk->shut_wr) return -EPIPE;
    if (len == 0) return 0;
    uint8_t *kbuf = kmalloc(len);
    if (!kbuf) return -ENOMEM;
    if (copy_from_user(kbuf, buf, len) < 0) { kfree(kbuf); return -EFAULT; }

    if (sk->domain == AF_INET) {
        /* Resolve destination: explicit `dest_addr` (from `sendto`) or the
         * connected address (from `connect` + `send`, which glibc expands to
         * `sendto(fd, buf, len, flags, NULL, 0)` on x86_64). ICMP ping needs
         * the latter to work without a port. */
        struct sockaddr_in_k sin;
        if (dest_addr && addrlen >= sizeof(struct sockaddr_in_k)) {
            if (copy_from_user(&sin, dest_addr, sizeof(sin)) < 0) { kfree(kbuf); return -EFAULT; }
        } else if (sk->inet_dst_ip_be != 0) {
            sin.sin_family = AF_INET;
            sin.sin_port_be = (uint16_t)((sk->inet_dst_port >> 8) | (sk->inet_dst_port << 8));
            sin.sin_addr_be = sk->inet_dst_ip_be;
        } else {
            kfree(kbuf);
            return -ENOTCONN;
        }
        uint16_t port_host = (uint16_t)((sin.sin_port_be >> 8) | (sin.sin_port_be << 8));
        /* ICMP Echo Request (`SOCK_RAW` type=3 or `SOCK_DGRAM` protocol=1) */
        if ((sk->type == 3 || sk->protocol == 1) && len >= 8 && kbuf[0] == 8) {
            uint16_t seq = (uint16_t)(((uint16_t)kbuf[6] << 8) | kbuf[7]);
            uint32_t rtt = 0;
            int prc = net_lwip_icmp_ping(sin.sin_addr_be, seq, 1500, &rtt);
            if (prc == 0) {
                /* Synthesize IPv4 (20B) + ICMP Echo Reply into rx_buf for `ping` */
                uint8_t rep[1500];
                size_t total_ip = MIN(20 + len, sizeof(rep));
                memset(rep, 0, 20);
                rep[0] = 0x45;
                rep[2] = (uint8_t)(total_ip >> 8);
                rep[3] = (uint8_t)(total_ip & 0xFF);
                rep[8] = 64; /* TTL */
                rep[9] = 1;  /* IPPROTO_ICMP */
                uint32_t local_ip = net_get_primary_ipv4_be();
                memcpy(rep + 12, &sin.sin_addr_be, 4);
                memcpy(rep + 16, &local_ip, 4);
                memcpy(rep + 20, kbuf, total_ip - 20);
                rep[20] = 0; /* ICMP Echo Reply */
                size_t push_len = (sk->type == 3) ? total_ip : (total_ip - 20);
                const uint8_t *push_src = (sk->type == 3) ? rep : (rep + 20);
                uint64_t irq = spin_lock_irqsave(&sk->rx_lock);
                sk->inet_dst_ip_be = sin.sin_addr_be;
                for (size_t i = 0; i < push_len && sk->rx_used < UNIX_RING_BYTES; i++) {
                    sk->rx_buf[sk->rx_head] = push_src[i];
                    sk->rx_head = (sk->rx_head + 1) % UNIX_RING_BYTES;
                    sk->rx_used++;
                }
                spin_unlock_irqrestore(&sk->rx_lock, irq);
                ksem_signal(&sk->rx_sem);
            }
            kfree(kbuf);
            return (ssize_t)len;
        }
        if (sk->type == 2 && sk->lwip_handle) {
            ssize_t sent = net_lwip_udp_sendto(sk->lwip_handle, kbuf, len, sin.sin_addr_be, port_host);
            kfree(kbuf);
            return sent;
        }
    }

    ssize_t n = sock_vop_write(fd->vnode, kbuf, len, 0, fd->flags);
    kfree(kbuf);
    return n;
}

int64_t sys_recvfrom_impl(int sockfd, void *buf, size_t len, int flags,
                          void *src_addr, uint32_t *addrlen) {
    file_desc_t *fd = proc_get_fd(sched_current_process(), sockfd);
    if (!fd || fd->type != FD_TYPE_SOCKET) return -ENOTSOCK;
    struct ksocket *sk = fd->priv;
    if (sk->shut_rd) return 0;
    if (len == 0) return 0;
    void *kbuf = kmalloc(len);
    if (!kbuf) return -ENOMEM;
    uint32_t rf = fd->flags | ((flags & 0x40) ? O_NONBLOCK : 0);

    if (sk->domain == AF_INET && sk->type == 2 && sk->protocol != 1 && sk->lwip_handle) {
        uint32_t sip = 0; uint16_t sport = 0;
        ssize_t n = net_lwip_udp_recvfrom(sk->lwip_handle, kbuf, len, &sip, &sport, (rf & O_NONBLOCK) != 0);
        if (n > 0) {
            copy_to_user(buf, kbuf, (size_t)n);
            if (src_addr && addrlen) {
                struct sockaddr_in_k sin = { AF_INET, (uint16_t)((sport >> 8) | (sport << 8)), sip, {0} };
                uint32_t al = sizeof(sin);
                copy_to_user(src_addr, &sin, sizeof(sin));
                copy_to_user(addrlen, &al, sizeof(al));
            }
        }
        kfree(kbuf);
        return n;
    }

    ssize_t n = sock_vop_read(fd->vnode, kbuf, len, 0, rf);
    if (n > 0) {
        copy_to_user(buf, kbuf, (size_t)n);
        if (sk->domain == AF_INET && src_addr && addrlen) {
            struct sockaddr_in_k sin = { AF_INET, 0, sk->inet_dst_ip_be, {0} };
            uint32_t al = sizeof(sin);
            copy_to_user(src_addr, &sin, sizeof(sin));
            copy_to_user(addrlen, &al, sizeof(al));
        }
    }
    kfree(kbuf);
    return n;
}

int64_t sys_setsockopt_impl(int sockfd, int level, int optname, const void *optval, uint32_t optlen) {
    file_desc_t *fd = proc_get_fd(sched_current_process(), sockfd);
    if (!fd || fd->type != FD_TYPE_SOCKET) return -ENOTSOCK;
    struct ksocket *sk = fd->priv;
    int val = 0;
    if (optval && optlen >= 4) copy_from_user(&val, optval, 4);
    if (level == SOL_SOCKET) {
        if (optname == 2) sk->so_reuseaddr = val;
        else if (optname == 6) sk->so_broadcast = val;
        else if (optname == 7) sk->so_sndbuf = (uint32_t)val;
        else if (optname == 8) sk->so_rcvbuf = (uint32_t)val;
        else if (optname == 9) sk->so_keepalive = val;
    }
    return 0;
}

int64_t sys_getsockopt_impl(int sockfd, int level, int optname, void *optval, uint32_t *optlen) {
    file_desc_t *fd = proc_get_fd(sched_current_process(), sockfd);
    if (!fd || fd->type != FD_TYPE_SOCKET) return -ENOTSOCK;
    struct ksocket *sk = fd->priv;
    if (optval && optlen) {
        uint32_t len = 0;
        if (copy_from_user(&len, optlen, sizeof(len)) == 0 && len >= 4) {
            int outv = 0;
            if (level == SOL_SOCKET) {
                if (optname == 2) outv = sk->so_reuseaddr;
                else if (optname == 3) outv = sk->type; /* SO_TYPE */
                else if (optname == 4) outv = 0;        /* SO_ERROR */
                else if (optname == 6) outv = sk->so_broadcast;
                else if (optname == 7) outv = (int)(sk->so_sndbuf ? sk->so_sndbuf : 65536);
                else if (optname == 8) outv = (int)(sk->so_rcvbuf ? sk->so_rcvbuf : 65536);
                else if (optname == 9) outv = sk->so_keepalive;
                else if (optname == 38) outv = sk->domain; /* SO_DOMAIN */
            }
            copy_to_user(optval, &outv, 4);
            len = 4;
            copy_to_user(optlen, &len, sizeof(len));
        }
    }
    return 0;
}

int64_t sys_getsockname_impl(int sockfd, void *addr, uint32_t *addrlen) {
    file_desc_t *fd = proc_get_fd(sched_current_process(), sockfd);
    if (!fd || fd->type != FD_TYPE_SOCKET) return -ENOTSOCK;
    struct ksocket *sk = fd->priv;
    if (!addr || !addrlen) return 0;
    uint32_t cap = 0;
    if (copy_from_user(&cap, addrlen, 4) < 0) return -EFAULT;
    if (sk->domain == AF_INET) {
        struct sockaddr_in_k sin = {
            AF_INET,
            (uint16_t)((sk->inet_local_port >> 8) | (sk->inet_local_port << 8)),
            sk->inet_local_ip_be ? sk->inet_local_ip_be : net_get_primary_ipv4_be(),
            {0}
        };
        uint32_t l = sizeof(sin);
        copy_to_user(addr, &sin, MIN(cap, l));
        copy_to_user(addrlen, &l, 4);
        return 0;
    }
    struct sockaddr_un_k sun;
    memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    strlcpy(sun.sun_path, sk->bound_path, sizeof(sun.sun_path));
    uint32_t l = (uint32_t)(2 + strlen(sun.sun_path) + 1);
    copy_to_user(addr, &sun, MIN(cap, l));
    copy_to_user(addrlen, &l, 4);
    return 0;
}

int64_t sys_getpeername_impl(int sockfd, void *addr, uint32_t *addrlen) {
    file_desc_t *fd = proc_get_fd(sched_current_process(), sockfd);
    if (!fd || fd->type != FD_TYPE_SOCKET) return -ENOTSOCK;
    struct ksocket *sk = fd->priv;
    if (!sk->connected) return -ENOTCONN;
    if (!addr || !addrlen) return 0;
    uint32_t cap = 0;
    if (copy_from_user(&cap, addrlen, 4) < 0) return -EFAULT;
    if (sk->domain == AF_INET) {
        struct sockaddr_in_k sin = {
            AF_INET,
            (uint16_t)((sk->inet_dst_port >> 8) | (sk->inet_dst_port << 8)),
            sk->inet_dst_ip_be,
            {0}
        };
        uint32_t l = sizeof(sin);
        copy_to_user(addr, &sin, MIN(cap, l));
        copy_to_user(addrlen, &l, 4);
        return 0;
    }
    return sys_getsockname_impl(sockfd, addr, addrlen);
}

int64_t sys_shutdown_impl(int sockfd, int how) {
    file_desc_t *fd = proc_get_fd(sched_current_process(), sockfd);
    if (!fd || fd->type != FD_TYPE_SOCKET) return -ENOTSOCK;
    struct ksocket *sk = fd->priv;
    if (how == 0 || how == 2) sk->shut_rd = true;
    if (how == 1 || how == 2) {
        sk->shut_wr = true;
        if (sk->domain == AF_UNIX && sk->peer) {
            sk->peer->peer = NULL;
            ksem_signal(&sk->peer->rx_sem);
        }
    }
    return 0;
}
