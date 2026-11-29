/*
 * RotexOS - Interrupt Descriptor Table (IDT), CPU Exception Diagnostics & IRQ Router
 */

#include <arch/x86_64/idt.h>
#include <arch/x86_64/gdt.h>
#include <arch/x86_64/cpu.h>
#include <arch/x86_64/apic.h>
#include <arch/x86_64/smp.h>
#include <sched/sched.h>
#include <mm/vmm.h>
#include <rotex/string.h>
#include <rotex/sync.h>
#include <rotex/klog.h>

struct PACKED idt_entry {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  ist;
    uint8_t  type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t zero;
};

struct PACKED idtr {
    uint16_t limit;
    uint64_t base;
};

#define MAX_SHARED_HANDLERS 4

struct irq_slot {
    irq_handler_fn fn;
    void          *ctx;
    const char    *name;
};

extern const uint64_t isr_stub_table[IDT_MAX_VECTORS];
extern NORETURN void iretq_jump_to_frame(struct interrupt_frame *frame);

static struct idt_entry g_idt[IDT_MAX_VECTORS] ALIGNED(16);
static struct irq_slot  g_irq_table[IDT_MAX_VECTORS][MAX_SHARED_HANDLERS];
static spinlock_t       g_irq_lock = SPINLOCK_INIT;

static const char *const g_exc_names[32] = {
    "Divide-by-Zero (#DE)",
    "Debug (#DB)",
    "Non-Maskable Interrupt (NMI)",
    "Breakpoint (#BP)",
    "Overflow (#OF)",
    "Bound Range Exceeded (#BR)",
    "Invalid Opcode (#UD)",
    "Device Not Available (#NM)",
    "Double Fault (#DF)",
    "Coprocessor Segment Overrun",
    "Invalid TSS (#TS)",
    "Segment Not Present (#NP)",
    "Stack-Segment Fault (#SS)",
    "General Protection Fault (#GP)",
    "Page Fault (#PF)",
    "Reserved",
    "x87 Floating-Point (#MF)",
    "Alignment Check (#AC)",
    "Machine Check (#MC)",
    "SIMD Floating-Point (#XM)",
    "Virtualization (#VE)",
    "Control Protection (#CP)",
    "Reserved", "Reserved", "Reserved", "Reserved", "Reserved", "Reserved",
    "Hypervisor Injection",
    "VMM Communication (#VC)",
    "Security Exception (#SX)",
    "Reserved"
};

static void idt_set_gate(uint8_t vec, uint64_t handler, uint8_t ist, uint8_t type_attr) {
    g_idt[vec].offset_low  = (uint16_t)(handler & 0xFFFF);
    g_idt[vec].selector    = KERNEL_CS;
    g_idt[vec].ist         = ist & 0x07;
    g_idt[vec].type_attr   = type_attr;
    g_idt[vec].offset_mid  = (uint16_t)((handler >> 16) & 0xFFFF);
    g_idt[vec].offset_high = (uint32_t)(handler >> 32);
    g_idt[vec].zero        = 0;
}

void idt_init(void) {
    memset(g_idt, 0, sizeof(g_idt));
    memset(g_irq_table, 0, sizeof(g_irq_table));

    for (int v = 0; v < IDT_MAX_VECTORS; v++) {
        uint8_t ist = 0;
        uint8_t attr = 0x8E; /* Present, DPL=0, 64-bit Interrupt Gate */
        if (v == 8)  ist = 1; /* Double Fault uses IST1 */
        if (v == 2)  ist = 2; /* NMI uses IST2 */
        if (v == 3)  attr = 0xEE; /* Breakpoint callable from Ring 3 */
        idt_set_gate((uint8_t)v, isr_stub_table[v], ist, attr);
    }

    idt_load_this_cpu();
}

void idt_load_this_cpu(void) {
    struct idtr idtr_val = {
        .limit = sizeof(g_idt) - 1,
        .base  = (uint64_t)&g_idt[0],
    };
    __asm__ volatile("lidt (%0)" : : "r"(&idtr_val) : "memory");
}

int irq_register_handler(uint8_t vector, irq_handler_fn handler, void *ctx, const char *name) {
    if (!handler) return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&g_irq_lock);
    for (int i = 0; i < MAX_SHARED_HANDLERS; i++) {
        if (g_irq_table[vector][i].fn == NULL) {
            g_irq_table[vector][i].fn   = handler;
            g_irq_table[vector][i].ctx  = ctx;
            g_irq_table[vector][i].name = name ? name : "irq";
            spin_unlock_irqrestore(&g_irq_lock, flags);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_irq_lock, flags);
    return -ENOSPC;
}

int irq_unregister_handler(uint8_t vector, irq_handler_fn handler, void *ctx) {
    uint64_t flags = spin_lock_irqsave(&g_irq_lock);
    for (int i = 0; i < MAX_SHARED_HANDLERS; i++) {
        if (g_irq_table[vector][i].fn == handler && g_irq_table[vector][i].ctx == ctx) {
            g_irq_table[vector][i].fn   = NULL;
            g_irq_table[vector][i].ctx  = NULL;
            g_irq_table[vector][i].name = NULL;
            spin_unlock_irqrestore(&g_irq_lock, flags);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_irq_lock, flags);
    return -ENOENT;
}

int irq_alloc_vector(irq_handler_fn handler, void *ctx, const char *name) {
    uint64_t flags = spin_lock_irqsave(&g_irq_lock);
    for (int v = IRQ_DYNAMIC_BASE; v < 240; v++) {
        if (g_irq_table[v][0].fn == NULL) {
            g_irq_table[v][0].fn   = handler;
            g_irq_table[v][0].ctx  = ctx;
            g_irq_table[v][0].name = name ? name : "msi";
            spin_unlock_irqrestore(&g_irq_lock, flags);
            return v;
        }
    }
    spin_unlock_irqrestore(&g_irq_lock, flags);
    return -ENOSPC;
}

NORETURN void iretq_restore_frame(struct interrupt_frame *frame) {
    iretq_jump_to_frame(frame);
}

void idt_dispatch_interrupt(struct interrupt_frame *frame) {
    uint8_t vec = (uint8_t)frame->vector;

    if (vec < 32) {
        /* Page Fault (#PF): give VMM a chance to resolve CoW or demand paging */
        if (vec == 14) {
            virt_addr_t cr2 = read_cr2();
            thread_t *cur = sched_current_thread();
            address_space_t *as = (cur && cur->proc && cur->proc->aspace)
                                ? cur->proc->aspace
                                : &g_kernel_aspace;
            if (vmm_handle_page_fault(as, cr2, frame->error_code)) {
                return;
            }

            /* If fault originated in Ring 3, isolate the faulting thread or process cleanly */
            if ((frame->cs & 3) == 3 && cur && cur->proc) {
                if (cur->proc->is_driver_proc) {
                    klog(KLOG_ERR, "trap",
                         "Ring-3 .sys driver '%s' (TID=%d) faulted at VA=%p RIP=%p ERR=%#llx (isolating thread)",
                         cur->name, cur->tid, (void *)cr2, (void *)frame->rip,
                         (unsigned long long)frame->error_code);
                    thread_exit(128 + 11);
                }
                klog(KLOG_ERR, "trap",
                     "PID %d (%s) SIGSEGV at VA=%p RIP=%p ERR=%#llx",
                     cur->proc->pid, cur->proc->name,
                     (void *)cr2, (void *)frame->rip,
                     (unsigned long long)frame->error_code);
                process_exit(cur->proc, 128 + 11);
            }

            kpanic("Unhandled Page Fault (%s) at CR2=%p, RIP=%p, ERR=%#llx",
                   g_exc_names[vec], (void *)cr2, (void *)frame->rip,
                   (unsigned long long)frame->error_code);
        }

        if ((frame->cs & 3) == 3) {
            thread_t *cur = sched_current_thread();
            if (cur && cur->proc) {
                if (cur->proc->is_driver_proc) {
                    klog(KLOG_ERR, "trap",
                         "Ring-3 .sys driver '%s' (TID=%d) exception %u (%s) at RIP=%p ERR=%#llx (isolating thread)",
                         cur->name, cur->tid, vec, g_exc_names[vec],
                         (void *)frame->rip, (unsigned long long)frame->error_code);
                    thread_exit(128 + 4);
                }
                klog(KLOG_ERR, "trap",
                     "PID %d (%s) exception %u (%s) at RIP=%p ERR=%#llx",
                     cur->proc->pid, cur->proc->name, vec, g_exc_names[vec],
                     (void *)frame->rip, (unsigned long long)frame->error_code);
                process_exit(cur->proc, 128 + 4);
            }
        }

        kpanic("CPU Exception %u: %s | RIP=%p RSP=%p ERR=%#llx CS=%#llx",
               vec, g_exc_names[vec],
               (void *)frame->rip, (void *)frame->rsp,
               (unsigned long long)frame->error_code,
               (unsigned long long)frame->cs);
    }

    if (vec == IRQ_SPURIOUS_VECTOR) {
        return;
    }

    if (vec == IRQ_IPI_PANIC) {
        for (;;) __asm__ volatile("cli; hlt");
    }

    if (vec == IRQ_IPI_TLB_SHOOT) {
        write_cr3(read_cr3());
        lapic_eoi();
        return;
    }

    if (vec == IRQ_IPI_RESCHED) {
        this_cpu()->reschedule_needed = true;
        lapic_eoi();
        sched_timer_tick(frame);
        return;
    }

    if (vec == IRQ_TIMER_VECTOR) {
        lapic_eoi();
        sched_timer_tick(frame);
        return;
    }

    /* Dispatch registered hardware/MSI IRQ handlers */
    for (int i = 0; i < MAX_SHARED_HANDLERS; i++) {
        irq_handler_fn fn = g_irq_table[vec][i].fn;
        if (fn) {
            fn(frame, g_irq_table[vec][i].ctx);
        }
    }

    lapic_eoi();
}
