/*
 * RotexOS - Symmetric Multiprocessing (SMP) Initialization & Per-CPU Bringup
 *
 * Uses Limine's MP request protocol (`LIMINE_MP_REQUEST_ID`) to boot all
 * Application Processors (APs) in parallel, initializing per-CPU GDT, TSS,
 * IDT, PAT, EFER/SYSCALL, Local APIC, and per-CPU 32-priority scheduler queues.
 */

#include <arch/x86_64/smp.h>
#include <arch/x86_64/cpu.h>
#include <arch/x86_64/gdt.h>
#include <arch/x86_64/idt.h>
#include <arch/x86_64/apic.h>
#include <abi/linux/syscall.h>
#include <mm/vmm.h>
#include <sched/sched.h>
#include <rotex/string.h>
#include <rotex/klog.h>
#include <limine.h>

__attribute__((used, section(".limine_requests")))
static volatile struct limine_mp_request g_mp_request = {
    .id = LIMINE_MP_REQUEST_ID,
    .revision = 0,
    .flags = 0 /* Do NOT force x2APIC so Windows 7 era CPUs work natively */
};

struct per_cpu_data g_cpus[MAX_CPUS];
uint32_t g_cpu_count = 1;
static volatile uint32_t g_online_cpus = 0;

static void init_cpu_runqueue(struct per_cpu_data *cpu) {
    spinlock_init(&cpu->rq_lock);
    cpu->rq_bitmap = 0;
    cpu->rq_count = 0;
    for (int p = 0; p < 32; p++) {
        list_init(&cpu->rq_queues[p]);
    }
}

void smp_init_bsp_early(void) {
    memset(g_cpus, 0, sizeof(g_cpus));

    struct per_cpu_data *bsp = &g_cpus[0];
    bsp->self = bsp;
    bsp->cpu_index = 0;
    bsp->is_bsp = true;
    bsp->online = true;
    init_cpu_runqueue(bsp);

    /* Install per-CPU pointer into GS_BASE before any `this_cpu()` call */
    wrmsr(MSR_GS_BASE, (uint64_t)bsp);
    wrmsr(MSR_KERNEL_GS_BASE, 0);

    cpu_enable_features_per_core();
    gdt_init_cpu(bsp);
    /* Restore GS_BASE after segment reload */
    wrmsr(MSR_GS_BASE, (uint64_t)bsp);
    wrmsr(MSR_KERNEL_GS_BASE, 0);

    g_online_cpus = 1;
}

static NORETURN void smp_ap_entry(struct limine_mp_info *mp_info) {
    __asm__ volatile("cli");

    uint32_t cpu_idx = (uint32_t)mp_info->extra_argument;
    struct per_cpu_data *cpu = &g_cpus[cpu_idx];

    /* Switch to our permanent kernel PML4 (with Shared Ring-3 Pot!) */
    vmm_switch_address_space(&g_kernel_aspace);

    /* Configure PAT4 = WC on this AP */
    wrmsr(MSR_PAT, 0x0007040100070406ULL);

    wrmsr(MSR_GS_BASE, (uint64_t)cpu);
    wrmsr(MSR_KERNEL_GS_BASE, 0);

    cpu_enable_features_per_core();
    gdt_init_cpu(cpu);
    wrmsr(MSR_GS_BASE, (uint64_t)cpu);
    wrmsr(MSR_KERNEL_GS_BASE, 0);

    idt_load_this_cpu();
    lapic_init_ap();
    syscall_init_cpu();
    sched_init_ap(cpu_idx);

    __atomic_store_n(&cpu->online, true, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_online_cpus, 1, __ATOMIC_SEQ_CST);

    /* Start 250 Hz preemptive Local APIC timer on this AP */
    lapic_timer_init(250);

    sched_enter_idle_loop();
}

void smp_boot_all_aps(void) {
    struct limine_mp_response *resp = g_mp_request.response;
    if (!resp || resp->cpu_count <= 1) {
        g_cpus[0].lapic_id = lapic_get_id();
        klog(KLOG_INFO, "smp", "Uniprocessor configuration (1 CPU online)");
        return;
    }

    uint32_t bsp_lapic = resp->bsp_lapic_id;
    g_cpus[0].lapic_id = bsp_lapic;

    uint32_t next_idx = 1;
    for (uint64_t i = 0; i < resp->cpu_count && next_idx < MAX_CPUS; i++) {
        struct limine_mp_info *info = resp->cpus[i];
        if (info->lapic_id == bsp_lapic) {
            continue;
        }

        uint32_t idx = next_idx++;
        struct per_cpu_data *ap = &g_cpus[idx];
        ap->self = ap;
        ap->cpu_index = idx;
        ap->lapic_id = info->lapic_id;
        ap->is_bsp = false;
        ap->online = false;
        init_cpu_runqueue(ap);

        info->extra_argument = idx;
        __atomic_store_n(&info->goto_address, smp_ap_entry, __ATOMIC_SEQ_CST);
    }

    g_cpu_count = next_idx;

    /* Wait up to 500 ms for all APs to report online */
    uint64_t start_ns = time_nanoseconds_since_boot();
    while (__atomic_load_n(&g_online_cpus, __ATOMIC_ACQUIRE) < g_cpu_count) {
        if ((time_nanoseconds_since_boot() - start_ns) > 500000000ULL) {
            break;
        }
        cpu_relax();
    }

    klog(KLOG_INFO, "smp",
         "SMP bringup complete: %u / %u logical CPU cores online",
         __atomic_load_n(&g_online_cpus, __ATOMIC_ACQUIRE),
         g_cpu_count);
}

struct per_cpu_data *smp_get_cpu(uint32_t cpu_index) {
    if (cpu_index >= g_cpu_count) return &g_cpus[0];
    return &g_cpus[cpu_index];
}

uint32_t smp_online_cpu_count(void) {
    return __atomic_load_n(&g_online_cpus, __ATOMIC_RELAXED);
}

void smp_send_reschedule(uint32_t cpu_index) {
    if (cpu_index >= g_cpu_count) return;
    struct per_cpu_data *target = &g_cpus[cpu_index];
    if (!target->online) return;
    if (cpu_index == this_cpu_id()) {
        target->reschedule_needed = true;
        return;
    }
    lapic_send_ipi(target->lapic_id, IRQ_IPI_RESCHED);
}

void smp_tlb_shootdown_all(void) {
    if (smp_online_cpu_count() > 1) {
        lapic_broadcast_ipi(IRQ_IPI_TLB_SHOOT, false);
    }
}
