/*
 * RotexOS - Preemptive 32-Priority O(1) SMP Scheduler, Semaphores & Mutexes
 *
 * Implements:
 *   - 32 distinct priority queues (0 = idle .. 31 = hard real-time) per CPU core
 *   - O(1) highest-priority selection via `31 - __builtin_clz(cpu->rq_bitmap)`
 *   - Preemptive Local APIC timer tick quantum slicing + cross-CPU reschedule IPIs
 *   - Load-balanced thread placement across online SMP cores
 *   - Sleeping semaphores (`ksemaphore_t` with timeout support) and mutexes
 *   - Process & Thread lifecycle (`fork`, `clone`, `wait4`, `exit`, Ring 3 entry)
 */

#include <sched/sched.h>
#include <arch/x86_64/smp.h>
#include <arch/x86_64/apic.h>
#include <arch/x86_64/gdt.h>
#include <arch/x86_64/cpu.h>
#include <mm/heap.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <fs/vfs.h>
#include <rotex/string.h>
#include <rotex/klog.h>

#define DEFAULT_TIME_SLICE_TICKS 4  /* ~16 ms at 250 Hz */

static spinlock_t g_proc_table_lock = SPINLOCK_INIT;
static LIST_HEAD(g_process_list);
static LIST_HEAD(g_sleep_queue);
static spinlock_t g_sleep_lock = SPINLOCK_INIT;

static volatile pid_t g_next_pid = 1;
static volatile tid_t g_next_tid = 1;
static volatile uint32_t g_rr_cpu_RR = 0;

static process_t *g_kernel_proc = NULL;
static bool g_sched_active = false;

static inline uint32_t quantum_for_priority(uint8_t prio) {
    if (prio >= 28) return 2;
    if (prio >= 20) return 3;
    if (prio >= 12) return 4;
    return 6;
}

static void rq_push_locked(struct per_cpu_data *cpu, thread_t *t) {
    uint8_t p = (t->priority > 31) ? 31 : t->priority;
    t->state = THREAD_READY;
    list_add_tail(&t->rq_node, &cpu->rq_queues[p]);
    cpu->rq_bitmap |= (1U << p);
    cpu->rq_count++;
}

static thread_t *rq_pop_highest_locked(struct per_cpu_data *cpu) {
    if (cpu->rq_bitmap == 0) {
        return NULL;
    }
    int highest = 31 - __builtin_clz(cpu->rq_bitmap);
    struct list_head *q = &cpu->rq_queues[highest];
    thread_t *t = list_first_entry(q, thread_t, rq_node);
    list_del(&t->rq_node);
    if (list_empty(q)) {
        cpu->rq_bitmap &= ~(1U << highest);
    }
    if (cpu->rq_count > 0) cpu->rq_count--;
    return t;
}

/* Peek highest priority waiting on CPU runqueue (-1 if empty) */
static int rq_peek_highest_prio_locked(struct per_cpu_data *cpu) {
    if (cpu->rq_bitmap == 0) return -1;
    return 31 - __builtin_clz(cpu->rq_bitmap);
}

/* Kernel thread initial trampoline */
struct kthread_start_ctx {
    kthread_entry_fn fn;
    void            *arg;
};

static NORETURN void kthread_trampoline(void) {
    /* Re-enable interrupts upon first context switch into new thread */
    __asm__ volatile("sti");
    thread_t *self = sched_current_thread();
    struct kthread_start_ctx *start = (struct kthread_start_ctx *)self->syscall_frame.rdi;
    kthread_entry_fn fn = start->fn;
    void *arg = start->arg;
    kfree(start);

    fn(arg);
    thread_exit(0);
}

/* Ring-3 user/driver thread initial trampoline */
static NORETURN void uthread_trampoline(void) {
    thread_t *self = sched_current_thread();
    struct per_cpu_data *cpu = this_cpu();

    tss_set_rsp0(cpu, self->kstack_top);
    vmm_switch_address_space(self->proc->aspace);
    fpu_restore_state(self->fpu_state);
    wrmsr(MSR_FS_BASE, self->fs_base);
    wrmsr(MSR_KERNEL_GS_BASE, self->gs_base);

    iretq_restore_frame(&self->syscall_frame);
}

static void idle_thread_fn(void *arg) {
    (void)arg;
    for (;;) {
        __asm__ volatile("sti; hlt");
        sched_yield();
    }
}

static thread_t *alloc_thread_base(process_t *proc, const char *name, uint8_t prio) {
    if (!proc) return NULL;
    thread_t *t = kzalloc(sizeof(thread_t));
    if (!t) return NULL;

    uint8_t *kstack = kzalloc(KERNEL_STACK_SIZE);
    if (!kstack) {
        kfree(t);
        return NULL;
    }

    t->tid = __atomic_fetch_add(&g_next_tid, 1, __ATOMIC_SEQ_CST);
    t->proc = proc;
    strlcpy(t->name, name ? name : "thread", sizeof(t->name));
    t->priority = (prio > 31) ? 31 : prio;
    t->base_priority = t->priority;
    t->time_slice = quantum_for_priority(t->priority);
    t->state = THREAD_READY;
    t->kstack_base = kstack;
    t->kstack_top = ALIGN_DOWN((uint64_t)(kstack + KERNEL_STACK_SIZE), 16);

    list_init(&t->rq_node);
    list_init(&t->wait_node);
    list_init(&t->proc_thread_node);
    list_init(&t->sleep_node);
    t->altstack_flags = 2; /* SS_DISABLE */
    t->affinity_mask = 0xFFFFFFFFFFFFFFFFULL;
    t->timer_slack_ns = 50000ULL;
    fpu_init_state(t->fpu_state);

    uint64_t flags = spin_lock_irqsave(&g_proc_table_lock);
    list_add_tail(&t->proc_thread_node, &proc->threads_list);
    spin_unlock_irqrestore(&g_proc_table_lock, flags);

    return t;
}

process_t *process_create(const char *name, process_t *parent, bool is_driver, bool user_space) {
    process_t *p = kzalloc(sizeof(process_t));
    if (!p) return NULL;

    list_init(&p->proc_list_node);
    list_init(&p->children_list);
    list_init(&p->sibling_node);
    list_init(&p->threads_list);
    spinlock_init(&p->fd_lock);
    spinlock_init(&p->sig_lock);
    ksem_init(&p->wait_child_sem, 0);

    if (parent == NULL && !user_space) {
        p->pid = 0; /* Kernel container process */
    } else if (is_driver) {
        p->pid = 0; /* Shared Ring-3 `.sys` Cauldron uses system PID 0 so userland `init` gets PID 1 */
    } else {
        p->pid = __atomic_fetch_add(&g_next_pid, 1, __ATOMIC_SEQ_CST);
    }

    p->parent = parent;
    p->ppid = parent ? parent->pid : 0;
    p->pgid = parent ? parent->pgid : p->pid;
    p->sid  = parent ? parent->sid  : p->pid;
    p->umask = parent ? parent->umask : 0022;
    p->uid   = parent ? parent->uid   : 0;
    p->euid  = parent ? parent->euid  : 0;
    p->suid  = parent ? parent->suid  : 0;
    p->fsuid = parent ? parent->fsuid : 0;
    p->gid   = parent ? parent->gid   : 0;
    p->egid  = parent ? parent->egid  : 0;
    p->sgid  = parent ? parent->sgid  : 0;
    p->fsgid = parent ? parent->fsgid : 0;
    p->dumpable = true;
    for (int r = 0; r < 16; r++) {
        p->rlimits[r].rlim_cur = (r == 7) ? MAX_FD_PER_PROC : (8ULL * 1024 * 1024);
        p->rlimits[r].rlim_max = (r == 7) ? MAX_FD_PER_PROC : UINT64_MAX;
    }
    if (parent) {
        memcpy(p->rlimits, parent->rlimits, sizeof(p->rlimits));
        memcpy(p->sup_groups, parent->sup_groups, sizeof(p->sup_groups));
        p->ngroups = parent->ngroups;
    }
    p->is_driver_proc = is_driver;
    p->is_kernel_proc = !user_space;

    strlcpy(p->name, name ? name : "proc", sizeof(p->name));
    strlcpy(p->cwd, parent ? parent->cwd : "/", sizeof(p->cwd));
    strlcpy(p->root_dir, parent && parent->root_dir[0] ? parent->root_dir : "/", sizeof(p->root_dir));

    if (user_space) {
        p->aspace = vmm_create_address_space();
        if (!p->aspace) {
            kfree(p);
            return NULL;
        }
    } else {
        p->aspace = &g_kernel_aspace;
    }

    uint64_t flags = spin_lock_irqsave(&g_proc_table_lock);
    list_add_tail(&p->proc_list_node, &g_process_list);
    if (parent) {
        list_add_tail(&p->sibling_node, &parent->children_list);
    }
    spin_unlock_irqrestore(&g_proc_table_lock, flags);

    return p;
}

thread_t *kthread_create(const char *name, kthread_entry_fn fn, void *arg, uint8_t priority) {
    thread_t *t = alloc_thread_base(g_kernel_proc, name, priority);
    if (!t) return NULL;

    struct kthread_start_ctx *start = kzalloc(sizeof(*start));
    if (!start) {
        kfree(t->kstack_base);
        kfree(t);
        return NULL;
    }
    start->fn = fn;
    start->arg = arg;
    t->syscall_frame.rdi = (uint64_t)start;

    /* Prepare synthetic callee-saved stack frame for `context_switch` */
    uint64_t *sp = (uint64_t *)t->kstack_top;
    *(--sp) = (uint64_t)kthread_trampoline; /* rip */
    *(--sp) = 0; /* rbp */
    *(--sp) = 0; /* rbx */
    *(--sp) = 0; /* r12 */
    *(--sp) = 0; /* r13 */
    *(--sp) = 0; /* r14 */
    *(--sp) = 0; /* r15 */
    t->rsp = (uint64_t)sp;

    return t;
}

thread_t *uthread_create(process_t *proc, const char *name, virt_addr_t entry_rip,
                         virt_addr_t user_rsp, uint8_t priority) {
    thread_t *t = alloc_thread_base(proc, name, priority);
    if (!t) return NULL;

    memset(&t->syscall_frame, 0, sizeof(t->syscall_frame));
    t->syscall_frame.rip    = entry_rip;
    t->syscall_frame.cs     = USER_CS;
    t->syscall_frame.rflags = RFLAGS_IF | (proc->is_driver_proc ? RFLAGS_IOPL_RING3 : 0);
    t->syscall_frame.rsp    = user_rsp;
    t->syscall_frame.ss     = USER_DS;

    uint64_t *sp = (uint64_t *)t->kstack_top;
    *(--sp) = (uint64_t)uthread_trampoline;
    *(--sp) = 0; /* rbp */
    *(--sp) = 0; /* rbx */
    *(--sp) = 0; /* r12 */
    *(--sp) = 0; /* r13 */
    *(--sp) = 0; /* r14 */
    *(--sp) = 0; /* r15 */
    t->rsp = (uint64_t)sp;

    return t;
}

void sched_init(void) {
    g_kernel_proc = process_create("kernel", NULL, false, false);
    KASSERT(g_kernel_proc != NULL);

    /* Wrap BSP's current boot thread as thread #1 and create BSP idle thread */
    struct per_cpu_data *bsp = &g_cpus[0];
    thread_t *boot_thread = alloc_thread_base(g_kernel_proc, "bsp_init", SCHED_PRIO_DRIVER);
    KASSERT(boot_thread != NULL);
    boot_thread->state = THREAD_RUNNING;
    boot_thread->assigned_cpu = 0;

    thread_t *idle0 = kthread_create("idle/0", idle_thread_fn, NULL, SCHED_PRIO_IDLE);
    KASSERT(idle0 != NULL);
    idle0->assigned_cpu = 0;

    bsp->current_thread = boot_thread;
    bsp->idle_thread = idle0;
    tss_set_rsp0(bsp, boot_thread->kstack_top);

    g_sched_active = true;
    klog(KLOG_INFO, "sched",
         "32-priority O(1) SMP scheduler initialized (priorities 0..31)");
}

void sched_init_ap(uint32_t cpu_index) {
    struct per_cpu_data *cpu = &g_cpus[cpu_index];
    char name[32];
    snprintf(name, sizeof(name), "idle/%u", cpu_index);

    thread_t *idle = kthread_create(name, idle_thread_fn, NULL, SCHED_PRIO_IDLE);
    KASSERT(idle != NULL);
    idle->assigned_cpu = cpu_index;
    idle->state = THREAD_RUNNING;

    cpu->idle_thread = idle;
    cpu->current_thread = idle;
    tss_set_rsp0(cpu, idle->kstack_top);
}

NORETURN void sched_enter_idle_loop(void) {
    idle_thread_fn(NULL);
    for (;;) __asm__ volatile("hlt");
}

/* Choose least-loaded online CPU for new runnable thread */
static uint32_t select_target_cpu(thread_t *t) {
    uint32_t online = smp_online_cpu_count();
    if (online <= 1) return 0;

    if (t->assigned_cpu < g_cpu_count && g_cpus[t->assigned_cpu].online) {
        if (g_cpus[t->assigned_cpu].rq_count == 0) {
            return t->assigned_cpu;
        }
    }

    uint32_t start = __atomic_fetch_add(&g_rr_cpu_RR, 1, __ATOMIC_RELAXED) % g_cpu_count;
    uint32_t best_cpu = 0;
    uint32_t best_load = UINT32_MAX;

    for (uint32_t i = 0; i < g_cpu_count; i++) {
        uint32_t c = (start + i) % g_cpu_count;
        if (!g_cpus[c].online) continue;
        uint32_t load = g_cpus[c].rq_count;
        if (load < best_load) {
            best_load = load;
            best_cpu = c;
        }
    }
    return best_cpu;
}

void sched_enqueue(thread_t *t) {
    if (!t || t->state == THREAD_ZOMBIE) return;
    uint32_t target_cpu = select_target_cpu(t);
    t->assigned_cpu = target_cpu;

    struct per_cpu_data *cpu = &g_cpus[target_cpu];
    uint64_t flags = spin_lock_irqsave(&cpu->rq_lock);
    if (t != cpu->idle_thread) {
        rq_push_locked(cpu, t);
    }
    bool preempt = (cpu->current_thread && t->priority > cpu->current_thread->priority);
    spin_unlock_irqrestore(&cpu->rq_lock, flags);

    if (preempt) {
        smp_send_reschedule(target_cpu);
    }
}

/* Wake any sleeping threads whose deadline has expired */
static void wake_expired_sleepers(uint64_t now_ns) {
    if (!spin_trylock(&g_sleep_lock)) {
        return;
    }
    thread_t *t, *tmp;
    list_for_each_entry_safe(t, tmp, &g_sleep_queue, sleep_node) {
        if (now_ns >= t->wake_deadline_ns) {
            list_del(&t->sleep_node);
            sched_enqueue(t);
        }
    }
    spin_unlock(&g_sleep_lock);
}

static void schedule_internal(spinlock_t *external_lock, uint64_t irq_flags) {
    if (!g_sched_active) {
        if (external_lock) spin_unlock_irqrestore(external_lock, irq_flags);
        return;
    }

    struct per_cpu_data *cpu = this_cpu();
    spin_lock(&cpu->rq_lock);

    if (external_lock) {
        spin_unlock(external_lock);
    }

    thread_t *prev = cpu->current_thread;
    if (prev && prev->state == THREAD_RUNNING && prev != cpu->idle_thread) {
        rq_push_locked(cpu, prev);
    }

    thread_t *next = rq_pop_highest_locked(cpu);
    if (!next) {
        /* Attempt opportunistic work-steal from busiest sibling core on SMP */
        if (g_cpu_count > 1) {
            for (uint32_t c = 0; c < g_cpu_count; c++) {
                if (c == cpu->cpu_index || !g_cpus[c].online || g_cpus[c].rq_count == 0) {
                    continue;
                }
                if (spin_trylock(&g_cpus[c].rq_lock)) {
                    next = rq_pop_highest_locked(&g_cpus[c]);
                    spin_unlock(&g_cpus[c].rq_lock);
                    if (next) {
                        next->assigned_cpu = cpu->cpu_index;
                        break;
                    }
                }
            }
        }
        if (!next) {
            next = cpu->idle_thread;
        }
    }

    next->state = THREAD_RUNNING;
    next->time_slice = quantum_for_priority(next->priority);
    cpu->reschedule_needed = false;

    if (next == prev) {
        spin_unlock_irqrestore(&cpu->rq_lock, irq_flags);
        return;
    }

    cpu->current_thread = next;
    cpu->context_switches++;

    /* Save/restore FPU, TLS bases, kernel RSP0, and CR3 */
    if (prev) {
        fpu_save_state(prev->fpu_state);
        if (prev->proc && !prev->proc->is_kernel_proc) {
            prev->fs_base = rdmsr(MSR_FS_BASE);
            prev->gs_base = rdmsr(MSR_KERNEL_GS_BASE);
        }
    }

    tss_set_rsp0(cpu, next->kstack_top);
    vmm_switch_address_space(next->proc ? next->proc->aspace : &g_kernel_aspace);
    fpu_restore_state(next->fpu_state);

    if (next->proc && !next->proc->is_kernel_proc) {
        wrmsr(MSR_FS_BASE, next->fs_base);
        wrmsr(MSR_KERNEL_GS_BASE, next->gs_base);
    }

    spin_unlock(&cpu->rq_lock);
    context_switch(&prev->rsp, next->rsp);
    irq_restore(irq_flags);
}

void sched_yield(void) {
    uint64_t flags = irq_save_disable();
    schedule_internal(NULL, flags);
}

void sched_block_current(spinlock_t *held_lock, uint64_t irq_flags) {
    thread_t *cur = sched_current_thread();
    if (cur) {
        cur->state = THREAD_BLOCKED;
    }
    schedule_internal(held_lock, irq_flags);
}

void sched_wakeup(thread_t *t) {
    if (!t) return;
    sched_enqueue(t);
}

void sched_sleep_ns(uint64_t ns) {
    if (ns == 0 || !g_sched_active) return;

    uint64_t deadline = time_nanoseconds_since_boot() + ns;
    uint64_t flags = spin_lock_irqsave(&g_sleep_lock);
    thread_t *cur = sched_current_thread();
    if (!cur || cur == this_cpu()->idle_thread) {
        spin_unlock_irqrestore(&g_sleep_lock, flags);
        time_udelay(ns / 1000ULL);
        return;
    }

    cur->wake_deadline_ns = deadline;
    cur->state = THREAD_SLEEPING;
    list_add_tail(&cur->sleep_node, &g_sleep_queue);
    schedule_internal(&g_sleep_lock, flags);
}

void sched_sleep_ms(uint64_t ms) {
    sched_sleep_ns(ms * 1000000ULL);
}

void sched_set_priority(thread_t *t, uint8_t new_prio) {
    if (!t) return;
    if (new_prio > 31) new_prio = 31;
    t->priority = new_prio;
    t->base_priority = new_prio;
}

void sched_timer_tick(struct interrupt_frame *frame) {
    (void)frame;
    if (!g_sched_active) return;

    struct per_cpu_data *cpu = this_cpu();
    cpu->ticks++;

    if (cpu->cpu_index == 0) {
        wake_expired_sleepers(time_nanoseconds_since_boot());
    }

    thread_t *cur = cpu->current_thread;
    if (!cur) return;

    if (cur->time_slice > 0) {
        cur->time_slice--;
    }

    spin_lock(&cpu->rq_lock);
    int top_waiting = rq_peek_highest_prio_locked(cpu);
    spin_unlock(&cpu->rq_lock);

    bool need_switch = cpu->reschedule_needed ||
                       (top_waiting > (int)cur->priority) ||
                       (cur->time_slice == 0 && top_waiting >= (int)cur->priority);

    if (need_switch) {
        uint64_t flags = irq_save_disable();
        schedule_internal(NULL, flags);
    }
}

thread_t *sched_current_thread(void) {
    if (!g_sched_active) return NULL;
    return this_cpu()->current_thread;
}

process_t *sched_current_process(void) {
    thread_t *t = sched_current_thread();
    return t ? t->proc : g_kernel_proc;
}

process_t *process_find_by_pid(pid_t pid) {
    process_t *found = NULL;
    uint64_t flags = spin_lock_irqsave(&g_proc_table_lock);
    process_t *p;
    list_for_each_entry(p, &g_process_list, proc_list_node) {
        if (p->pid == pid) {
            found = p;
            break;
        }
    }
    spin_unlock_irqrestore(&g_proc_table_lock, flags);
    return found;
}

thread_t *thread_find_by_tid(tid_t tid) {
    thread_t *found = NULL;
    uint64_t flags = spin_lock_irqsave(&g_proc_table_lock);
    process_t *p;
    list_for_each_entry(p, &g_process_list, proc_list_node) {
        thread_t *t;
        list_for_each_entry(t, &p->threads_list, proc_thread_node) {
            if (t->tid == tid) {
                found = t;
                break;
            }
        }
        if (found) break;
    }
    spin_unlock_irqrestore(&g_proc_table_lock, flags);
    return found;
}

NORETURN void thread_exit(int exit_code) {
    thread_t *cur = sched_current_thread();
    KASSERT(cur != NULL);

    /* Clear `clear_child_tid` and wake futex if requested by pthread/glibc */
    if (cur->clear_child_tid != 0 && cur->proc && !cur->proc->is_kernel_proc) {
        uint32_t zero = 0;
        copy_to_user((void *)cur->clear_child_tid, &zero, sizeof(zero));
    }

    /* Check if this is the last live thread in the process */
    bool last_thread = true;
    uint64_t flags = spin_lock_irqsave(&g_proc_table_lock);
    cur->state = THREAD_ZOMBIE;
    if (cur->proc && !cur->proc->is_kernel_proc && !cur->proc->is_driver_proc) {
        thread_t *other;
        list_for_each_entry(other, &cur->proc->threads_list, proc_thread_node) {
            if (other != cur && other->state != THREAD_ZOMBIE) {
                last_thread = false;
                break;
            }
        }
    } else {
        last_thread = false;
    }
    spin_unlock_irqrestore(&g_proc_table_lock, flags);

    if (last_thread && cur->proc) {
        cur->proc->exit_code = exit_code;
        cur->proc->exited = true;
        for (int i = 0; i < MAX_FD_PER_PROC; i++) {
            proc_close_fd(cur->proc, i);
        }
        if (cur->proc->parent) {
            ksem_signal(&cur->proc->parent->wait_child_sem);
        }
    }

    uint64_t irq = irq_save_disable();
    schedule_internal(NULL, irq);
    for (;;) __asm__ volatile("hlt");
}

NORETURN void process_exit(process_t *proc, int exit_code) {
    if (!proc) {
        thread_exit(exit_code);
    }
    proc->exit_code = exit_code;
    proc->exited = true;
    for (int i = 0; i < MAX_FD_PER_PROC; i++) {
        proc_close_fd(proc, i);
    }
    if (proc->parent) {
        ksem_signal(&proc->parent->wait_child_sem);
    }
    thread_exit(exit_code);
}

/* ==========================================================================
 * Counting Semaphores & Sleeping Mutexes (`rotex/sync.h`)
 * ========================================================================== */

void ksem_init(ksemaphore_t *sem, uint32_t initial_count) {
    spinlock_init(&sem->lock);
    sem->count = initial_count;
    list_init(&sem->waiters);
}

bool ksem_trywait(ksemaphore_t *sem) {
    uint64_t flags = spin_lock_irqsave(&sem->lock);
    bool ok = false;
    if (sem->count > 0) {
        sem->count--;
        ok = true;
    }
    spin_unlock_irqrestore(&sem->lock, flags);
    return ok;
}

int ksem_wait_timeout(ksemaphore_t *sem, uint64_t timeout_ms) {
    if (timeout_ms == 0) {
        return ksem_trywait(sem) ? 0 : -ETIMEDOUT;
    }

    if (!g_sched_active || !sched_current_thread() ||
        sched_current_thread() == this_cpu()->idle_thread) {
        uint64_t waited = 0;
        while (!ksem_trywait(sem)) {
            if (timeout_ms != UINT64_MAX && waited >= timeout_ms) {
                return -ETIMEDOUT;
            }
            time_mdelay(1);
            waited++;
        }
        return 0;
    }

    if (timeout_ms == UINT64_MAX) {
        for (;;) {
            uint64_t flags = spin_lock_irqsave(&sem->lock);
            if (sem->count > 0) {
                sem->count--;
                spin_unlock_irqrestore(&sem->lock, flags);
                return 0;
            }
            thread_t *cur = sched_current_thread();
            list_add_tail(&cur->wait_node, &sem->waiters);
            sched_block_current(&sem->lock, flags);
        }
    }

    uint64_t deadline = time_nanoseconds_since_boot() + timeout_ms * 1000000ULL;
    while (!ksem_trywait(sem)) {
        if (time_nanoseconds_since_boot() >= deadline) {
            return -ETIMEDOUT;
        }
        sched_sleep_ms(1);
    }
    return 0;
}

void ksem_wait(ksemaphore_t *sem) {
    (void)ksem_wait_timeout(sem, UINT64_MAX);
}

void ksem_signal(ksemaphore_t *sem) {
    uint64_t flags = spin_lock_irqsave(&sem->lock);
    if (!list_empty(&sem->waiters)) {
        thread_t *waiter = list_first_entry(&sem->waiters, thread_t, wait_node);
        list_del(&waiter->wait_node);
        spin_unlock_irqrestore(&sem->lock, flags);
        sched_wakeup(waiter);
        return;
    }
    sem->count++;
    spin_unlock_irqrestore(&sem->lock, flags);
}

void kmutex_init(kmutex_t *mtx) {
    ksem_init(&mtx->sem, 1);
    mtx->owner_tid = 0;
}

void kmutex_lock(kmutex_t *mtx) {
    ksem_wait(&mtx->sem);
    thread_t *cur = sched_current_thread();
    mtx->owner_tid = cur ? cur->tid : -1;
}

bool kmutex_trylock(kmutex_t *mtx) {
    if (!ksem_trywait(&mtx->sem)) return false;
    thread_t *cur = sched_current_thread();
    mtx->owner_tid = cur ? cur->tid : -1;
    return true;
}

void kmutex_unlock(kmutex_t *mtx) {
    mtx->owner_tid = 0;
    ksem_signal(&mtx->sem);
}
