/*
 * RotexOS - Per-CPU GDT & TSS64 Setup
 */

#include <arch/x86_64/gdt.h>
#include <arch/x86_64/smp.h>
#include <mm/heap.h>
#include <rotex/string.h>

static struct gdt_entry make_gdt_entry(uint8_t access, uint8_t gran) {
    struct gdt_entry e;
    e.limit_low   = 0xFFFF;
    e.base_low    = 0;
    e.base_mid    = 0;
    e.access      = access;
    e.granularity = gran;
    e.base_high   = 0;
    return e;
}

void gdt_init_cpu(struct per_cpu_data *cpu) {
    memset(&cpu->gdt, 0, sizeof(cpu->gdt));
    memset(&cpu->tss, 0, sizeof(cpu->tss));

    /* Allocate dedicated IST1 (Double Fault) and IST2 (NMI) stacks */
    if (!cpu->ist1_stack) {
        cpu->ist1_stack = kzalloc(IST_STACK_SIZE);
    }
    if (!cpu->ist2_stack) {
        cpu->ist2_stack = kzalloc(IST_STACK_SIZE);
    }

    if (cpu->ist1_stack) {
        cpu->tss.ist[0] = (uint64_t)(cpu->ist1_stack + IST_STACK_SIZE);
    }
    if (cpu->ist2_stack) {
        cpu->tss.ist[1] = (uint64_t)(cpu->ist2_stack + IST_STACK_SIZE);
    }
    cpu->tss.iomap_base = sizeof(struct tss64);

    /* 0x08: Kernel Code 64 (Present, Ring 0, Exec/Read, Long Mode) */
    cpu->gdt.kernel_code = make_gdt_entry(0x9A, 0xAF);
    /* 0x10: Kernel Data 64 (Present, Ring 0, Read/Write) */
    cpu->gdt.kernel_data = make_gdt_entry(0x92, 0xCF);
    /* 0x18: User Code 32 (Present, Ring 3, Exec/Read, 32-bit compat) */
    cpu->gdt.user_code32 = make_gdt_entry(0xFA, 0xCF);
    /* 0x20: User Data 64 (Present, Ring 3, Read/Write) */
    cpu->gdt.user_data   = make_gdt_entry(0xF2, 0xCF);
    /* 0x28: User Code 64 (Present, Ring 3, Exec/Read, Long Mode) */
    cpu->gdt.user_code64 = make_gdt_entry(0xFA, 0xAF);

    /* 0x30: 64-bit Available TSS System Descriptor */
    uint64_t tss_base  = (uint64_t)&cpu->tss;
    uint32_t tss_limit = sizeof(struct tss64) - 1;
    cpu->gdt.tss_desc.limit_low   = (uint16_t)(tss_limit & 0xFFFF);
    cpu->gdt.tss_desc.base_low    = (uint16_t)(tss_base & 0xFFFF);
    cpu->gdt.tss_desc.base_mid    = (uint8_t)((tss_base >> 16) & 0xFF);
    cpu->gdt.tss_desc.access      = 0x89; /* Present, Ring 0, Available 64-bit TSS */
    cpu->gdt.tss_desc.granularity = (uint8_t)((tss_limit >> 16) & 0x0F);
    cpu->gdt.tss_desc.base_high   = (uint8_t)((tss_base >> 24) & 0xFF);
    cpu->gdt.tss_desc.base_upper  = (uint32_t)(tss_base >> 32);
    cpu->gdt.tss_desc.reserved    = 0;

    struct gdtr gdtr_val = {
        .limit = sizeof(struct gdt_table) - 1,
        .base  = (uint64_t)&cpu->gdt,
    };

    /* Load GDTR, far-return reload CS=0x08, reload data segments, and load TR=0x30 */
    __asm__ volatile(
        "lgdt (%0)\n\t"
        "pushq $0x08\n\t"
        "leaq 1f(%%rip), %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n\t"
        "1:\n\t"
        "movw $0x10, %%ax\n\t"
        "movw %%ax, %%ds\n\t"
        "movw %%ax, %%es\n\t"
        "movw %%ax, %%ss\n\t"
        "xorw %%ax, %%ax\n\t"
        "movw %%ax, %%fs\n\t"
        "movw $0x30, %%ax\n\t"
        "ltr %%ax\n\t"
        :
        : "r"(&gdtr_val)
        : "rax", "memory"
    );
}

void tss_set_rsp0(struct per_cpu_data *cpu, uint64_t rsp0) {
    cpu->tss.rsp0 = rsp0;
    cpu->kernel_rsp = rsp0;
}
