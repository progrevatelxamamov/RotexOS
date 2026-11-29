/*
 * RotexOS - Global Descriptor Table (GDT) & Task State Segment (TSS)
 *
 * Segment selector layout is designed specifically to satisfy AMD64/Intel64
 * SYSCALL / SYSRET ordering requirements:
 *   0x08: Kernel Code 64
 *   0x10: Kernel Data 64
 *   0x18: User Compat Code 32 (STAR[63:48] base)
 *   0x20: User Data 64        (STAR[63:48] + 8  -> SS = 0x23)
 *   0x28: User Code 64        (STAR[63:48] + 16 -> CS = 0x2B)
 *   0x30: 16-byte System TSS Descriptor (per-CPU)
 */

#ifndef ROTEX_ARCH_GDT_H
#define ROTEX_ARCH_GDT_H

#include <rotex/types.h>

#define GDT_KERNEL_CODE     0x08
#define GDT_KERNEL_DATA     0x10
#define GDT_USER_CODE32     0x18
#define GDT_USER_DATA       0x20
#define GDT_USER_CODE64     0x28
#define GDT_TSS_LO          0x30

#define RPL_RING0           0x00
#define RPL_RING3           0x03

#define USER_CS             (GDT_USER_CODE64 | RPL_RING3) /* 0x2B */
#define USER_DS             (GDT_USER_DATA   | RPL_RING3) /* 0x23 */
#define KERNEL_CS           (GDT_KERNEL_CODE | RPL_RING0) /* 0x08 */
#define KERNEL_DS           (GDT_KERNEL_DATA | RPL_RING0) /* 0x10 */

struct PACKED tss64 {
    uint32_t reserved0;
    uint64_t rsp0;          /* Kernel stack loaded on Ring 3 -> Ring 0 trap */
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist[7];        /* Interrupt Stack Table (IST1 = Double Fault, IST2 = NMI) */
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;    /* Offset to I/O permission bitmap */
};

struct PACKED gdt_entry {
    uint16_t limit_low;
    uint16_t base_low;
    uint8_t  base_mid;
    uint8_t  access;
    uint8_t  granularity;
    uint8_t  base_high;
};

struct PACKED gdt_tss_entry {
    uint16_t limit_low;
    uint16_t base_low;
    uint8_t  base_mid;
    uint8_t  access;
    uint8_t  granularity;
    uint8_t  base_high;
    uint32_t base_upper;
    uint32_t reserved;
};

struct PACKED gdt_table {
    struct gdt_entry     null_desc;
    struct gdt_entry     kernel_code;
    struct gdt_entry     kernel_data;
    struct gdt_entry     user_code32;
    struct gdt_entry     user_data;
    struct gdt_entry     user_code64;
    struct gdt_tss_entry tss_desc;
};

struct PACKED gdtr {
    uint16_t limit;
    uint64_t base;
};

struct per_cpu_data;

void gdt_init_cpu(struct per_cpu_data *cpu);
void tss_set_rsp0(struct per_cpu_data *cpu, uint64_t rsp0);

#endif /* ROTEX_ARCH_GDT_H */
