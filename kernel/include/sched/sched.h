/*
 * RotexOS - Preemptive 32-Priority SMP Scheduler, Processes & Threads
 *
 * Priority levels:
 *   0       : Idle priority (per-CPU idle threads only)
 *   1 .. 15 : Normal / Background user priorities (nice +19 .. 0)
 *   16      : Default interactive user priority (KDE Plasma / Wayland apps)
 *   17 .. 23: High-priority interactive / compositor / PipeWire audio threads
 *   24 .. 29: Ring-3 `.sys` driver service threads & Linux kmod workers
 *   30 .. 31: Hard real-time IRQ bottom-half & audio/USB isochronous threads
 *
 * Uses O(1) per-CPU 32-bit priority bitmaps (`31 - __builtin_clz(bitmap)`)
 * with round-robin time-slicing within equal priority queues and cross-CPU
 * work stealing / load balancing.
 */

#ifndef ROTEX_SCHED_H
#define ROTEX_SCHED_H

#include <rotex/types.h>
#include <rotex/list.h>
#include <rotex/sync.h>
#include <arch/x86_64/cpu.h>
#include <arch/x86_64/idt.h>
#include <mm/vmm.h>

#define SCHED_NUM_PRIORITIES    32
#define SCHED_PRIO_MIN          0
#define SCHED_PRIO_IDLE         0
#define SCHED_PRIO_LOW          8
#define SCHED_PRIO_DEFAULT      16
#define SCHED_PRIO_COMPOSITOR   22
#define SCHED_PRIO_DRIVER       26
#define SCHED_PRIO_REALTIME     31
#define SCHED_PRIO_MAX          31

#define MAX_FD_PER_PROC         256
#define MAX_SIGNALS             64
#define TASK_NAME_MAX           64

typedef enum {
    THREAD_READY    = 0,
    THREAD_RUNNING  = 1,
    THREAD_BLOCKED  = 2,
    THREAD_SLEEPING = 3,
    THREAD_ZOMBIE   = 4,
} thread_state_t;

/* Callee-saved register context for fast assembly `context_switch` */
struct cpu_context {
    uint64_t r15;
    uint64_t r14;
    uint64_t r13;
    uint64_t r12;
    uint64_t rbx;
    uint64_t rbp;
    uint64_t rip;
};

struct file_desc;
struct vfs_node;
struct process;

/* Signal action structure (Linux rt_sigaction ABI compatible) */
struct k_sigaction {
    virt_addr_t handler;
    uint64_t    flags;
    virt_addr_t restorer;
    uint64_t    mask;
};

/* Process Control Block (PCB) - shared by threads in a thread group */
typedef struct process {
    struct list_head    proc_list_node;
    struct list_head    children_list;
    struct list_head    sibling_node;
    struct list_head    threads_list;

    pid_t               pid;            /* Linux TGID */
    pid_t               ppid;
    pid_t               pgid;
    pid_t               sid;
    struct process     *parent;

    char                name[TASK_NAME_MAX];
    char                exe_path[256];
    char                cwd[256];

    address_space_t    *aspace;
    bool                is_driver_proc; /* Runs in Ring 3 with IOPL=3 & .sys privileges */
    bool                is_kernel_proc;

    uid_t               uid, euid, suid, fsuid;
    gid_t               gid, egid, sgid, fsgid;
    gid_t               sup_groups[32];
    uint32_t            ngroups;
    mode_t              umask;
    char                root_dir[256];
    bool                dumpable;
    int                 pdeathsig;
    int                 child_subreaper;
    uint32_t            personality;
    int                 sched_policy;
    struct { uint64_t rlim_cur, rlim_max; } rlimits[16];
    uint64_t            itimer_interval_ns[3];
    uint64_t            itimer_deadline_ns[3];
    uint64_t            utime_ticks;
    uint64_t            stime_ticks;

    /* File descriptor table */
    spinlock_t          fd_lock;
    struct file_desc   *fds[MAX_FD_PER_PROC];
    uint32_t            fd_flags[MAX_FD_PER_PROC]; /* FD_CLOEXEC */

    /* Signal table */
    spinlock_t          sig_lock;
    struct k_sigaction  sigactions[MAX_SIGNALS + 1];

    /* Exit & wait4 synchronization */
    int                 exit_code;
    int                 term_sig;
    volatile bool       exited;
    volatile bool       stopped;
    ksemaphore_t        wait_child_sem;
} process_t;

/* Thread Control Block (TCB) - schedulable entity */
typedef struct thread {
    struct list_head        rq_node;
    struct list_head        wait_node;
    struct list_head        proc_thread_node;
    struct list_head        sleep_node;

    tid_t                   tid;
    process_t              *proc;
    char                    name[TASK_NAME_MAX];

    volatile thread_state_t state;
    uint8_t                 priority;       /* 0 .. 31 */
    uint8_t                 base_priority;
    uint32_t                time_slice;     /* Remaining ticks in quantum */
    uint32_t                assigned_cpu;
    uint64_t                wake_deadline_ns;

    /* Saved kernel execution state */
    uint64_t                rsp;            /* Saved kernel stack pointer */
    uint8_t                *kstack_base;
    uint64_t                kstack_top;

    /* User TLS & Linux tid pointers */
    uint64_t                fs_base;
    uint64_t                gs_base;
    virt_addr_t             set_child_tid;
    virt_addr_t             clear_child_tid;
    virt_addr_t             robust_list_head;

    /* Per-thread signal mask, pending signals & alternate signal stack */
    uint64_t                sig_mask;
    uint64_t                sig_pending;
    virt_addr_t             altstack_sp;
    size_t                  altstack_size;
    int                     altstack_flags;
    uint64_t                affinity_mask;
    uint64_t                timer_slack_ns;
    virt_addr_t             rseq_abi_va;
    uint32_t                rseq_len;
    uint64_t                utime_ticks;
    uint64_t                stime_ticks;

    /* Last user interrupt/syscall frame for fork/clone/signals */
    struct interrupt_frame  syscall_frame;

    /* 64-byte aligned FPU/SSE/AVX context */
    uint8_t                 fpu_state[FPU_CTX_MAX_SIZE] ALIGNED(64);
} thread_t;

typedef void (*kthread_entry_fn)(void *arg);

void       sched_init(void);
void       sched_init_ap(uint32_t cpu_index);
NORETURN void sched_enter_idle_loop(void);

process_t *process_create(const char *name, process_t *parent, bool is_driver, bool user_space);
thread_t  *kthread_create(const char *name, kthread_entry_fn fn, void *arg, uint8_t priority);
thread_t  *uthread_create(process_t *proc, const char *name, virt_addr_t entry_rip,
                          virt_addr_t user_rsp, uint8_t priority);

void       sched_enqueue(thread_t *t);
void       sched_yield(void);
void       sched_sleep_ns(uint64_t ns);
void       sched_sleep_ms(uint64_t ms);
void       sched_set_priority(thread_t *t, uint8_t new_prio);
void       sched_timer_tick(struct interrupt_frame *frame);
void       sched_block_current(spinlock_t *held_lock, uint64_t irq_flags);
void       sched_wakeup(thread_t *t);
NORETURN void thread_exit(int exit_code);
NORETURN void process_exit(process_t *proc, int exit_code);

thread_t  *sched_current_thread(void);
process_t *sched_current_process(void);
process_t *process_find_by_pid(pid_t pid);
thread_t  *thread_find_by_tid(tid_t tid);
int        sched_kill_process(pid_t pid, int sig);
int        sched_kill_pgrp(pid_t pgid, int sig);
int        sched_kill_thread(pid_t tgid, tid_t tid, int sig);
uint32_t   sched_count_processes(void);

/* Context switch routine implemented in `src/arch/x86_64/switch.S` */
void context_switch(uint64_t *old_rsp, uint64_t new_rsp);

#endif /* ROTEX_SCHED_H */
