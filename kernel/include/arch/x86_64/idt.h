/*
 * RotexOS - Interrupt Descriptor Table (IDT) & Interrupt Frame
 */

#ifndef ROTEX_ARCH_IDT_H
#define ROTEX_ARCH_IDT_H

#include <rotex/types.h>

#define IDT_MAX_VECTORS     256

/* Reserved vector assignments */
#define IRQ_BASE_VECTOR     32
#define IRQ_TIMER_VECTOR    32  /* Local APIC periodic/oneshot preemption timer */
#define IRQ_KEYBOARD_VECTOR 33
#define IRQ_CASCADE_VECTOR  34
#define IRQ_COM2_VECTOR     35
#define IRQ_COM1_VECTOR     36
#define IRQ_RTC_VECTOR      40
#define IRQ_MOUSE_VECTOR    44
#define IRQ_DYNAMIC_BASE    48  /* MSI / MSI-X / PCI / IOAPIC dynamic vectors */
#define IRQ_IPI_RESCHED     250 /* SMP reschedule IPI */
#define IRQ_IPI_TLB_SHOOT   251 /* SMP TLB shootdown IPI */
#define IRQ_IPI_PANIC       252 /* SMP halt all CPUs IPI */
#define IRQ_SPURIOUS_VECTOR 255 /* Local APIC spurious interrupt */

/* Full CPU register frame saved by ISR stubs and SYSCALL entry */
struct PACKED interrupt_frame {
    uint64_t r15;
    uint64_t r14;
    uint64_t r13;
    uint64_t r12;
    uint64_t r11;
    uint64_t r10;
    uint64_t r9;
    uint64_t r8;
    uint64_t rbp;
    uint64_t rdi;
    uint64_t rsi;
    uint64_t rdx;
    uint64_t rcx;
    uint64_t rbx;
    uint64_t rax;

    uint64_t vector;
    uint64_t error_code;

    /* Pushed automatically by CPU on interrupt/exception (or synthesized on syscall) */
    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
    uint64_t rsp;
    uint64_t ss;
};

typedef void (*irq_handler_fn)(struct interrupt_frame *frame, void *ctx);

void idt_init(void);
void idt_load_this_cpu(void);

int  irq_register_handler(uint8_t vector, irq_handler_fn handler, void *ctx, const char *name);
int  irq_unregister_handler(uint8_t vector, irq_handler_fn handler, void *ctx);
int  irq_alloc_vector(irq_handler_fn handler, void *ctx, const char *name);

/* Assembly return helper to drop straight into an interrupt_frame (Ring 0 or Ring 3) */
NORETURN void iretq_restore_frame(struct interrupt_frame *frame);

#endif /* ROTEX_ARCH_IDT_H */
