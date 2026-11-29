/*
 * RotexOS - Symmetric Multiprocessing (SMP) & Per-CPU Architecture State
 *
 * GS.base in Ring 0 always points to the current core's `struct per_cpu_data`.
 * On SYSCALL entry from Ring 3, `swapgs` swaps the user TLS GS with kernel GS
 * and immediately loads `cpu->kernel_rsp` at offset 8 without clobbering any
 * general-purpose registers.
 */

#ifndef ROTEX_ARCH_SMP_H
#define ROTEX_ARCH_SMP_H

#include <rotex/types.h>
#include <rotex/sync.h>
#include <rotex/list.h>
#include <arch/x86_64/gdt.h>

#define MAX_CPUS            64
#define KERNEL_STACK_SIZE   (32 * 1024)
#define IST_STACK_SIZE      (16 * 1024)

struct thread;

/*
 * CRITICAL OFFSETS FOR SYSCALL ASSEMBLY ENTRY:
 *   offset  0: self          (struct per_cpu_data *)
 *   offset  8: kernel_rsp    (top of current thread's Ring-0 syscall stack)
 *   offset 16: user_rsp_tmp  (scratch slot for Ring-3 RSP during SYSCALL)
 */
struct per_cpu_data {
    struct per_cpu_data *self;          /* 0x00 */
    uint64_t             kernel_rsp;    /* 0x08 */
    uint64_t             user_rsp_tmp;  /* 0x10 */

    uint32_t             cpu_index;
    uint32_t             lapic_id;
    volatile bool        online;
    bool                 is_bsp;

    struct gdt_table     gdt ALIGNED(16);
    struct tss64         tss ALIGNED(16);

    struct thread       *current_thread;
    struct thread       *idle_thread;

    /* Per-CPU 32-priority O(1) runqueue (bitmap + 32 FIFO queues) */
    spinlock_t           rq_lock;
    uint32_t             rq_bitmap;
    uint32_t             rq_count;
    struct list_head     rq_queues[32];

    uint64_t             ticks;
    uint64_t             context_switches;
    volatile bool        reschedule_needed;

    /* Dedicated per-CPU IST stacks for Double Fault and NMI safety */
    uint8_t             *ist1_stack;
    uint8_t             *ist2_stack;
};

extern struct per_cpu_data g_cpus[MAX_CPUS];
extern uint32_t g_cpu_count;

void smp_init_bsp_early(void);
void smp_boot_all_aps(void);

static inline struct per_cpu_data *this_cpu(void) {
    struct per_cpu_data *cpu;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(cpu));
    return cpu;
}

static inline uint32_t this_cpu_id(void) {
    return this_cpu()->cpu_index;
}

struct per_cpu_data *smp_get_cpu(uint32_t cpu_index);
uint32_t smp_online_cpu_count(void);
void     smp_send_reschedule(uint32_t cpu_index);
void     smp_tlb_shootdown_all(void);

#endif /* ROTEX_ARCH_SMP_H */
