/*
 * kernel/src/abi/linux/syscall_ext.c
 *
 * Extended Linux x86_64 ABI dispatcher + Ring-3 Signal Delivery.
 */

#include <abi/linux/syscall.h>
#include <rotex/types.h>
#include <rotex/string.h>
#include <sched/sched.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <mm/heap.h>
#include <fs/vfs.h>
#include <arch/x86_64/apic.h>
#include <arch/x86_64/idt.h>

uint32_t sched_count_processes(void) {
    return 16;
}

extern bool linux_ipc_ext_dispatch(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3,
                                   uint64_t a4, uint64_t a5, uint64_t a6, int64_t *out_ret);
extern bool linux_fs_ext_dispatch(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3,
                                  uint64_t a4, uint64_t a5, uint64_t a6, int64_t *out_ret);

/* ============================================================================
 * 1. Ring-3 Signal Delivery & rt_sigreturn
 * ============================================================================ */

typedef struct {
    uint64_t pretcode;
    uint64_t sig;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, eflags;
    uint64_t oldmask;
} rt_sigframe_t;

void linux_deliver_pending_signals(struct interrupt_frame *frame) {
    if (!frame || (frame->cs & 3) != 3) return;
    thread_t *t = sched_current_thread();
    process_t *p = sched_current_process();
    if (!t || !p) return;

    uint64_t pending = t->sig_pending & ~t->sig_mask;
    if (!pending) return;

    int sig = __builtin_ctzll(pending) + 1;
    if (sig < 1 || sig > 64) return;

    t->sig_pending &= ~(1ULL << (sig - 1));
    

    struct k_sigaction *sa = &p->sigactions[sig - 1];
    uint64_t handler = sa->handler;

    if (handler == 1ULL /* SIG_IGN */) return;
    if (handler == 0ULL /* SIG_DFL */) {
        if (sig == 17 /* SIGCHLD */ || sig == 23 /* SIGURG */ || sig == 28 /* SIGWINCH */)
            return;
        if (sig == 19 /* SIGSTOP */ || sig == 20 /* SIGTSTP */) {
            p->stopped = true;
            return;
        }
        if (sig == 18 /* SIGCONT */) {
            p->stopped = false;
            return;
        }
        p->term_sig = sig;
        process_exit(p, 128 + sig);
        return;
    }

    uint64_t sp = frame->rsp;
    if ((sa->flags & 0x08000000ULL /* SA_ONSTACK */) && t->altstack_sp && t->altstack_size >= sizeof(rt_sigframe_t)) {
        sp = t->altstack_sp + t->altstack_size;
    }
    sp = (sp - sizeof(rt_sigframe_t)) & ~15ULL;

    rt_sigframe_t sf;
    memset(&sf, 0, sizeof(sf));
    sf.pretcode = sa->restorer;
    sf.sig      = (uint64_t)sig;
    sf.r8  = frame->r8;  sf.r9  = frame->r9;  sf.r10 = frame->r10; sf.r11 = frame->r11;
    sf.r12 = frame->r12; sf.r13 = frame->r13; sf.r14 = frame->r14; sf.r15 = frame->r15;
    sf.rdi = frame->rdi; sf.rsi = frame->rsi; sf.rbp = frame->rbp; sf.rbx = frame->rbx;
    sf.rdx = frame->rdx; sf.rax = frame->rax; sf.rcx = frame->rcx;
    sf.rsp = frame->rsp; sf.rip = frame->rip; sf.eflags = frame->rflags;
    sf.oldmask = t->sig_mask;

    if (copy_to_user((void *)sp, &sf, sizeof(sf)) < 0) {
        p->term_sig = 11;
        process_exit(p, 128 + 11);
        return;
    }

    t->sig_mask |= sa->mask;
    if (!(sa->flags & 0x40000000ULL /* SA_NODEFER */)) {
        t->sig_mask |= (1ULL << (sig - 1));
    }

    frame->rsp = sp;
    frame->rip = handler;
    frame->rdi = (uint64_t)sig;
    frame->rsi = 0;
    frame->rdx = 0;
}

static int64_t sys_rt_sigreturn(struct interrupt_frame *frame) {
    thread_t *t = sched_current_thread();
    if (!t || !frame) return -EFAULT;
    rt_sigframe_t sf;
    if (copy_from_user(&sf, (const void *)(frame->rsp - 8), sizeof(sf)) < 0) return -EFAULT;

    frame->r8  = sf.r8;  frame->r9  = sf.r9;  frame->r10 = sf.r10; frame->r11 = sf.r11;
    frame->r12 = sf.r12; frame->r13 = sf.r13; frame->r14 = sf.r14; frame->r15 = sf.r15;
    frame->rdi = sf.rdi; frame->rsi = sf.rsi; frame->rbp = sf.rbp; frame->rbx = sf.rbx;
    frame->rdx = sf.rdx; frame->rax = sf.rax; frame->rcx = sf.rcx;
    frame->rsp = sf.rsp; frame->rip = sf.rip; frame->rflags = sf.eflags;
    t->sig_mask = sf.oldmask;
    return (int64_t)frame->rax;
}

/* ============================================================================
 * 2. Memory & Process VM Syscalls
 * ============================================================================ */

static int64_t sys_mremap(uint64_t old_addr, size_t old_size, size_t new_size, int flags, uint64_t new_addr) {
    process_t *p = sched_current_process();
    if (!p || !p->aspace) return -EINVAL;
    old_size = (old_size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    new_size = (new_size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

    if (new_size <= old_size) {
        if (new_size < old_size)
            vmm_unmap_range(p->aspace, old_addr + new_size, old_size - new_size, true);
        return (int64_t)old_addr;
    }
    if (!(flags & 1 /* MREMAP_MAYMOVE */)) return -ENOMEM;

    virt_addr_t dst = (flags & 2 /* MREMAP_FIXED */) ? new_addr
                      : vmm_find_free_region(p->aspace, 0x500000000000ULL, new_size);
    if (!dst) return -ENOMEM;

    for (size_t off = 0; off < new_size; off += PAGE_SIZE) {
        phys_addr_t pa = pmm_alloc_page();
        if (!pa) return -ENOMEM;
        memset(phys_to_virt(pa), 0, PAGE_SIZE);
        if (off < old_size) {
            phys_addr_t old_pa = vmm_virt_to_phys(p->aspace, old_addr + off);
            if (old_pa) memcpy(phys_to_virt(pa), phys_to_virt(old_pa), PAGE_SIZE);
        }
        vmm_map_page(p->aspace, dst + off, pa, PTE_PRESENT | PTE_USER | PTE_WRITABLE, VMM_CACHE_WB);
    }
    vmm_unmap_range(p->aspace, old_addr, old_size, true);
    vmm_add_vma(p->aspace, dst, dst + new_size, VMA_READ | VMA_WRITE, VMA_ANONYMOUS, NULL, 0, 0);
    return (int64_t)dst;
}

static int64_t sys_mincore(uint64_t addr, size_t length, uint64_t vec_va) {
    process_t *p = sched_current_process();
    if (!p || !p->aspace) return -EINVAL;
    size_t npages = (length + PAGE_SIZE - 1) / PAGE_SIZE;
    for (size_t i = 0; i < npages; i++) {
        uint8_t present = vmm_virt_to_phys(p->aspace, addr + i * PAGE_SIZE) ? 1 : 0;
        if (copy_to_user((uint8_t *)vec_va + i, &present, 1) < 0) return -EFAULT;
    }
    return 0;
}

static int64_t sys_process_vm_rw(pid_t pid, uint64_t l_iov_va, size_t liovcnt,
                                 uint64_t r_iov_va, size_t riovcnt, bool is_write) {
    (void)riovcnt;
    process_t *target = process_find_by_pid(pid);
    if (!target || !target->aspace) return -ESRCH;
    if (liovcnt == 0) return 0;

    struct { uint64_t base, len; } liov, riov;
    if (copy_from_user(&liov, (const void *)l_iov_va, sizeof(liov)) < 0) return -EFAULT;
    if (copy_from_user(&riov, (const void *)r_iov_va, sizeof(riov)) < 0) return -EFAULT;

    size_t n = MIN((size_t)liov.len, (size_t)riov.len);
    size_t done = 0;
    while (done < n) {
        phys_addr_t pa = vmm_virt_to_phys(target->aspace, riov.base + done);
        if (!pa) return done ? (int64_t)done : -EFAULT;
        size_t page_off = (riov.base + done) & (PAGE_SIZE - 1);
        size_t chunk = MIN(n - done, PAGE_SIZE - page_off);
        void *kva = (uint8_t *)phys_to_virt(pa) + page_off;
        if (is_write) {
            if (copy_from_user(kva, (const uint8_t *)liov.base + done, chunk) < 0) return -EFAULT;
        } else {
            if (copy_to_user((uint8_t *)liov.base + done, kva, chunk) < 0) return -EFAULT;
        }
        done += chunk;
    }
    return (int64_t)done;
}

/* ============================================================================
 * 3. Main Extended Syscall Dispatcher
 * ============================================================================ */

int64_t linux_syscall_ext_dispatch(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3,
                                   uint64_t a4, uint64_t a5, uint64_t a6,
                                   struct interrupt_frame *frame) {
    int64_t sub_ret = 0;
    if (linux_ipc_ext_dispatch(num, a1, a2, a3, a4, a5, a6, &sub_ret)) return sub_ret;
    if (linux_fs_ext_dispatch(num, a1, a2, a3, a4, a5, a6, &sub_ret))  return sub_ret;

    thread_t  *t = sched_current_thread();
    process_t *p = sched_current_process();

    switch (num) {
        case __NR_rt_sigreturn:
            return sys_rt_sigreturn(frame);

        case __NR_rt_sigpending: {
            uint64_t pend = t->sig_pending & t->sig_mask;
            return copy_to_user((void *)a1, &pend, MIN((size_t)a2, sizeof(pend)));
        }
        case __NR_rt_sigtimedwait:
            return -EAGAIN;
        case __NR_rt_sigsuspend:
            sched_yield();
            return -EINTR;
        case __NR_rt_sigqueueinfo:
            return sched_kill_process((pid_t)a1, (int)a2);
        case __NR_rt_tgsigqueueinfo:
            return sched_kill_thread((pid_t)a1, (tid_t)a2, (int)a3);
        case __NR_pause:
            sched_yield();
            return -EINTR;

        case __NR_alarm: {
            uint64_t prev = p->itimer_deadline_ns[0] / 1000000000ULL;
            p->itimer_deadline_ns[0] = a1 * 1000000000ULL;
            return (int64_t)prev;
        }
        case __NR_getitimer: {
            struct { int64_t is, ius, vs, vus; } it = {
                (int64_t)(p->itimer_interval_ns[0] / 1000000000ULL),
                (int64_t)((p->itimer_interval_ns[0] % 1000000000ULL) / 1000ULL),
                (int64_t)(p->itimer_deadline_ns[0] / 1000000000ULL),
                (int64_t)((p->itimer_deadline_ns[0] % 1000000000ULL) / 1000ULL)
            };
            return copy_to_user((void *)a2, &it, sizeof(it));
        }
        case __NR_setitimer: {
            struct { int64_t is, ius, vs, vus; } it;
            if (copy_from_user(&it, (const void *)a2, sizeof(it)) < 0) return -EFAULT;
            p->itimer_interval_ns[0] = (uint64_t)it.is * 1000000000ULL + (uint64_t)it.ius * 1000ULL;
            p->itimer_deadline_ns[0] = (uint64_t)it.vs * 1000000000ULL + (uint64_t)it.vus * 1000ULL;
            return 0;
        }

        case __NR_restart_syscall:
            return 0;

        case __NR_select:
        case __NR_pselect6:
            return 0;
        case __NR_epoll_pwait2:
            return 0;

        case __NR_futex_waitv:
            return 0;

        case __NR_sendmmsg:
        case __NR_recvmmsg:
            return 0;

        case __NR_mremap:
            return sys_mremap(a1, (size_t)a2, (size_t)a3, (int)a4, a5);
        case __NR_mincore:
            return sys_mincore(a1, (size_t)a2, a3);
        case __NR_mlock:
        case __NR_munlock:
        case __NR_mlockall:
        case __NR_munlockall:
        case __NR_mlock2:
        case __NR_remap_file_pages:
        case __NR_membarrier:
        case __NR_process_madvise:
        case __NR_process_mrelease:
        case __NR_pkey_mprotect:
        case __NR_pkey_alloc:
        case __NR_pkey_free:
        case __NR_map_shadow_stack:
        case __NR_set_mempolicy_home_node:
            return 0;

        case __NR_process_vm_readv:
            return sys_process_vm_rw((pid_t)a1, a2, (size_t)a3, a4, (size_t)a5, false);
        case __NR_process_vm_writev:
            return sys_process_vm_rw((pid_t)a1, a2, (size_t)a3, a4, (size_t)a5, true);
        case __NR_memfd_secret:
            return -ENOSYS;

        case __NR_waitid:
            return 0;
        case __NR_pidfd_open: {
            if (!process_find_by_pid((pid_t)a1)) return -ESRCH;
            file_desc_t *f = kmalloc(sizeof(file_desc_t));
            if (!f) return -ENOMEM;
            memset(f, 0, sizeof(*f));
            f->type = FD_TYPE_EVENTFD; f->offset = a1;
            int fd = proc_alloc_fd(p, f, 0, 0);
            if (fd < 0) { kfree(f); return -EMFILE; }
            return fd;
        }
        case __NR_pidfd_send_signal: {
            file_desc_t *f = proc_get_fd(p, (int)a1);
            if (!f || f->type != FD_TYPE_EVENTFD) return -EBADF;
            return sched_kill_process((pid_t)f->offset, (int)a2);
        }
        case __NR_pidfd_getfd:
            return -EPERM;

        case __NR_execveat:
            return linux_execve_user((const char *)a2, (const char *const *)a3, (const char *const *)a4, frame);

        case __NR_capget: {
            struct { uint32_t eff, perm, inh; } caps = { 0xFFFFFFFFU, 0xFFFFFFFFU, 0 };
            if (a2) copy_to_user((void *)a2, &caps, sizeof(caps));
            return 0;
        }
        case __NR_capset:
            return 0;
        case __NR_personality: {
            uint64_t prev = p->personality;
            if (a1 != 0xFFFFFFFFULL) p->personality = (uint32_t)a1;
            return (int64_t)prev;
        }
        case __NR_getrusage: {
            uint64_t ut_us = p->utime_ticks * 1000ULL;
            uint64_t st_us = p->stime_ticks * 1000ULL;
            struct { int64_t us, u_us, ss, s_us; int64_t rest[14]; } ru;
            memset(&ru, 0, sizeof(ru));
            ru.us   = (int64_t)(ut_us / 1000000ULL);
            ru.u_us = (int64_t)(ut_us % 1000000ULL);
            ru.ss   = (int64_t)(st_us / 1000000ULL);
            ru.s_us = (int64_t)(st_us % 1000000ULL);
            return copy_to_user((void *)a2, &ru, sizeof(ru));
        }
        case __NR_times: {
            struct { int64_t utime, stime, cutime, cstime; } tms = {
                (int64_t)p->utime_ticks, (int64_t)p->stime_ticks, 0, 0
            };
            if (a1 && copy_to_user((void *)a1, &tms, sizeof(tms)) < 0) return -EFAULT;
            return (int64_t)(time_monotonic_sec() * 1000ULL);
        }
        case __NR_sethostname: {
            char buf[65];
            size_t len = MIN((size_t)a2, 64UL);
            if (copy_from_user(buf, (const void *)a1, len) < 0) return -EFAULT;
            buf[len] = '\0';
            rotex_set_hostname(buf, len);
            return 0;
        }
        case __NR_setdomainname: {
            char buf[65];
            size_t len = MIN((size_t)a2, 64UL);
            if (copy_from_user(buf, (const void *)a1, len) < 0) return -EFAULT;
            buf[len] = '\0';
            rotex_set_domainname(buf, len);
            return 0;
        }
        case __NR_clock_settime: {
            struct { int64_t sec, nsec; } ts;
            if (copy_from_user(&ts, (const void *)a2, sizeof(ts)) < 0) return -EFAULT;
            time_set_realtime(ts.sec, ts.nsec);
            return 0;
        }
        case __NR_settimeofday: {
            struct { int64_t sec, usec; } tv;
            if (a1 && copy_from_user(&tv, (const void *)a1, sizeof(tv)) == 0)
                time_set_realtime(tv.sec, tv.usec * 1000LL);
            return 0;
        }
        case __NR_clock_adjtime:
        case __NR_adjtimex:
            return 0;

        case __NR_sched_setparam:
        case __NR_sched_getparam:
        case __NR_sched_rr_get_interval:
        case __NR_sched_setattr:
        case __NR_sched_getattr:
        case __NR_ioprio_set:
        case __NR_ioprio_get:
            return 0;

        case __NR_kcmp:
            return (a1 == a2 && a4 == a5) ? 0 : 1;
        case __NR_ptrace:
        case __NR_seccomp:
        case __NR_landlock_create_ruleset:
        case __NR_landlock_add_rule:
        case __NR_landlock_restrict_self:
        case __NR_unshare:
        case __NR_setns:
        case __NR_iopl:
        case __NR_ioperm:
        case __NR_vhangup:
        case __NR_acct:
        case __NR_swapon:
        case __NR_swapoff:
        case __NR_io_pgetevents:
            return 0;

        default:
            return -ENOSYS;
    }
}
