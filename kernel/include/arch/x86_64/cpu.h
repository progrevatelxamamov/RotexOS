/*
 * RotexOS - Low-Level x86_64 CPU, Port I/O, MSR, FPU/SSE, and Control Registers
 *
 * Baseline target: x86-64 v1 (SSE2 + FXSAVE/FXRSTOR, standard on all 64-bit
 * CPUs including Windows 7 era Intel Core 2 / AMD Athlon 64 X2 / Phenom),
 * with runtime CPUID feature detection for modern extensions (XSAVE, AVX,
 * SMEP, SMAP, FSGSBASE, PCID, INVPCID, X2APIC).
 */

#ifndef ROTEX_ARCH_CPU_H
#define ROTEX_ARCH_CPU_H

#include <rotex/types.h>

/* Model Specific Registers */
#define MSR_APIC_BASE       0x0000001BU
#define MSR_EFER            0xC0000080U
#define MSR_STAR            0xC0000081U
#define MSR_LSTAR           0xC0000082U
#define MSR_CSTAR           0xC0000083U
#define MSR_SFMASK          0xC0000084U
#define MSR_FS_BASE         0xC0000100U
#define MSR_GS_BASE         0xC0000101U
#define MSR_KERNEL_GS_BASE  0xC0000102U
#define MSR_PAT             0x00000277U

/* EFER bits */
#define EFER_SCE            (1ULL << 0)   /* SYSCALL/SYSRET enable */
#define EFER_LME            (1ULL << 8)
#define EFER_LMA            (1ULL << 10)
#define EFER_NXE            (1ULL << 11)  /* No-Execute enable */

/* CR0 / CR4 bits */
#define CR0_MP              (1ULL << 1)
#define CR0_EM              (1ULL << 2)
#define CR0_TS              (1ULL << 3)
#define CR0_WP              (1ULL << 16)
#define CR4_PAE             (1ULL << 5)
#define CR4_PGE             (1ULL << 7)
#define CR4_OSFXSR          (1ULL << 9)
#define CR4_OSXMMEXCPT      (1ULL << 10)
#define CR4_UMIP            (1ULL << 11)
#define CR4_FSGSBASE        (1ULL << 16)
#define CR4_PCIDE           (1ULL << 17)
#define CR4_OSXSAVE         (1ULL << 18)
#define CR4_SMEP            (1ULL << 20)
#define CR4_SMAP            (1ULL << 21)

/* RFLAGS bits */
#define RFLAGS_IF           (1ULL << 9)
#define RFLAGS_DF           (1ULL << 10)
#define RFLAGS_IOPL_MASK    (3ULL << 12)
#define RFLAGS_IOPL_RING3   (3ULL << 12)  /* Allow Ring 3 .sys drivers port I/O */
#define RFLAGS_AC           (1ULL << 18)

/* Port I/O */
static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline void outw(uint16_t port, uint16_t val) {
    __asm__ volatile("outw %0, %1" : : "a"(val), "Nd"(port));
}

static inline void outl(uint16_t port, uint32_t val) {
    __asm__ volatile("outl %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb(uint16_t port) {
    uint8_t ret;
    __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline uint16_t inw(uint16_t port) {
    uint16_t ret;
    __asm__ volatile("inw %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline uint32_t inl(uint16_t port) {
    uint32_t ret;
    __asm__ volatile("inl %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline void io_wait(void) {
    outb(0x80, 0);
}

/* MSR access */
static inline uint64_t rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

static inline void wrmsr(uint32_t msr, uint64_t val) {
    uint32_t lo = (uint32_t)val;
    uint32_t hi = (uint32_t)(val >> 32);
    __asm__ volatile("wrmsr" : : "a"(lo), "d"(hi), "c"(msr) : "memory");
}

/* Control registers & TLB */
static inline uint64_t read_cr0(void) {
    uint64_t val;
    __asm__ volatile("mov %%cr0, %0" : "=r"(val));
    return val;
}

static inline void write_cr0(uint64_t val) {
    __asm__ volatile("mov %0, %%cr0" : : "r"(val) : "memory");
}

static inline uint64_t read_cr2(void) {
    uint64_t val;
    __asm__ volatile("mov %%cr2, %0" : "=r"(val));
    return val;
}

static inline uint64_t read_cr3(void) {
    uint64_t val;
    __asm__ volatile("mov %%cr3, %0" : "=r"(val));
    return val;
}

static inline void write_cr3(uint64_t val) {
    __asm__ volatile("mov %0, %%cr3" : : "r"(val) : "memory");
}

static inline uint64_t read_cr4(void) {
    uint64_t val;
    __asm__ volatile("mov %%cr4, %0" : "=r"(val));
    return val;
}

static inline void write_cr4(uint64_t val) {
    __asm__ volatile("mov %0, %%cr4" : : "r"(val) : "memory");
}

static inline void invlpg(virt_addr_t vaddr) {
    __asm__ volatile("invlpg (%0)" : : "r"(vaddr) : "memory");
}

static inline uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static inline void cpuid(uint32_t leaf, uint32_t subleaf,
                         uint32_t *eax, uint32_t *ebx,
                         uint32_t *ecx, uint32_t *edx) {
    __asm__ volatile("cpuid"
                     : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
                     : "a"(leaf), "c"(subleaf));
}

/* Detected CPU feature flags across Windows 7 era & modern CPUs */
struct cpu_features {
    char     vendor[16];
    char     brand[52];
    bool     has_sse2;
    bool     has_sse3;
    bool     has_ssse3;
    bool     has_sse4_1;
    bool     has_sse4_2;
    bool     has_xsave;
    bool     has_avx;
    bool     has_avx2;
    bool     has_x2apic;
    bool     has_smep;
    bool     has_smap;
    bool     has_fsgsbase;
    bool     has_pcid;
    bool     has_invpcid;
    bool     has_nx;
    bool     has_1gb_pages;
    bool     has_invariant_tsc;
    uint32_t fpu_save_size;
};

extern struct cpu_features g_cpu_features;

void cpu_detect_features(void);
void cpu_enable_features_per_core(void);

/* FPU / SSE / XSAVE context management (512-byte FXSAVE fallback for Win7 PCs) */
#define FPU_CTX_MAX_SIZE 2688
#define FPU_CTX_ALIGN    64

void fpu_init_state(uint8_t *state_buf);
void fpu_save_state(uint8_t *state_buf);
void fpu_restore_state(const uint8_t *state_buf);

#endif /* ROTEX_ARCH_CPU_H */
