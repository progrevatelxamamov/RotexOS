/*
 * RotexOS - CPUID Feature Detection & Per-Core Control Register Setup
 *
 * Baseline: Works cleanly on Windows 7 era x86_64 PCs (Intel Core 2 Duo / Quad,
 * Nehalem, Sandy Bridge, AMD Athlon 64 X2, Phenom II, FX) using SSE2 + FXSAVE,
 * while dynamically unlocking modern extensions (XSAVE/AVX, FSGSBASE, SMEP, NX)
 * when running on newer CPUs.
 */

#include <arch/x86_64/cpu.h>
#include <rotex/string.h>
#include <rotex/klog.h>

struct cpu_features g_cpu_features;

void cpu_detect_features(void) {
    memset(&g_cpu_features, 0, sizeof(g_cpu_features));
    g_cpu_features.fpu_save_size = 512; /* Standard FXSAVE size */

    uint32_t eax, ebx, ecx, edx;
    cpuid(0, 0, &eax, &ebx, &ecx, &edx);
    uint32_t max_basic = eax;

    memcpy(&g_cpu_features.vendor[0], &ebx, 4);
    memcpy(&g_cpu_features.vendor[4], &edx, 4);
    memcpy(&g_cpu_features.vendor[8], &ecx, 4);
    g_cpu_features.vendor[12] = '\0';

    if (max_basic >= 1) {
        cpuid(1, 0, &eax, &ebx, &ecx, &edx);
        g_cpu_features.has_sse2    = (edx & (1U << 26)) != 0;
        g_cpu_features.has_sse3    = (ecx & (1U << 0))  != 0;
        g_cpu_features.has_ssse3   = (ecx & (1U << 9))  != 0;
        g_cpu_features.has_sse4_1  = (ecx & (1U << 19)) != 0;
        g_cpu_features.has_sse4_2  = (ecx & (1U << 20)) != 0;
        g_cpu_features.has_x2apic  = (ecx & (1U << 21)) != 0;
        g_cpu_features.has_xsave   = (ecx & (1U << 26)) != 0;
        g_cpu_features.has_avx     = (ecx & (1U << 28)) != 0;
        g_cpu_features.has_pcid    = (ecx & (1U << 17)) != 0;
    }

    if (max_basic >= 7) {
        cpuid(7, 0, &eax, &ebx, &ecx, &edx);
        g_cpu_features.has_fsgsbase = (ebx & (1U << 0))  != 0;
        g_cpu_features.has_avx2     = (ebx & (1U << 5))  != 0;
        g_cpu_features.has_smep     = (ebx & (1U << 7))  != 0;
        g_cpu_features.has_invpcid  = (ebx & (1U << 10)) != 0;
        g_cpu_features.has_smap     = (ebx & (1U << 20)) != 0;
    }

    /* Extended CPUID leaves */
    cpuid(0x80000000U, 0, &eax, &ebx, &ecx, &edx);
    uint32_t max_ext = eax;
    if (max_ext >= 0x80000001U) {
        cpuid(0x80000001U, 0, &eax, &ebx, &ecx, &edx);
        g_cpu_features.has_nx        = (edx & (1U << 20)) != 0;
        g_cpu_features.has_1gb_pages = (edx & (1U << 26)) != 0;
    }

    if (max_ext >= 0x80000004U) {
        uint32_t *brand_u32 = (uint32_t *)g_cpu_features.brand;
        cpuid(0x80000002U, 0, &brand_u32[0], &brand_u32[1], &brand_u32[2], &brand_u32[3]);
        cpuid(0x80000003U, 0, &brand_u32[4], &brand_u32[5], &brand_u32[6], &brand_u32[7]);
        cpuid(0x80000004U, 0, &brand_u32[8], &brand_u32[9], &brand_u32[10], &brand_u32[11]);
        g_cpu_features.brand[48] = '\0';
    } else {
        strlcpy(g_cpu_features.brand, "Generic x86_64 Processor", sizeof(g_cpu_features.brand));
    }

    if (max_ext >= 0x80000007U) {
        cpuid(0x80000007U, 0, &eax, &ebx, &ecx, &edx);
        g_cpu_features.has_invariant_tsc = (edx & (1U << 8)) != 0;
    }

    klog(KLOG_INFO, "cpu",
         "%s (%s) [SSE2=%d SSE4.2=%d AVX=%d AVX2=%d NX=%d FSGSBASE=%d]",
         g_cpu_features.brand,
         g_cpu_features.vendor,
         g_cpu_features.has_sse2,
         g_cpu_features.has_sse4_2,
         g_cpu_features.has_avx,
         g_cpu_features.has_avx2,
         g_cpu_features.has_nx,
         g_cpu_features.has_fsgsbase);
}

void cpu_enable_features_per_core(void) {
    /* Enable NXE and SYSCALL/SYSRET in EFER */
    uint64_t efer = rdmsr(MSR_EFER);
    efer |= EFER_SCE;
    if (g_cpu_features.has_nx) {
        efer |= EFER_NXE;
    }
    wrmsr(MSR_EFER, efer);

    /* Configure CR0: clear EM, set MP + WP (Write Protect in Ring 0 for CoW safety) */
    uint64_t cr0 = read_cr0();
    cr0 &= ~(CR0_EM | CR0_TS);
    cr0 |= (CR0_MP | CR0_WP);
    write_cr0(cr0);

    /* Configure CR4: SSE/FXSR + PGE + optional FSGSBASE + optional SMEP */
    uint64_t cr4 = read_cr4();
    cr4 |= (CR4_OSFXSR | CR4_OSXMMEXCPT | CR4_PGE);
    if (g_cpu_features.has_fsgsbase) {
        cr4 |= CR4_FSGSBASE;
    }
    if (g_cpu_features.has_smep) {
        cr4 |= CR4_SMEP;
    }
    if (g_cpu_features.has_xsave) {
        cr4 |= CR4_OSXSAVE;
    }
    write_cr4(cr4);

    /* If XSAVE is present, enable x87 + SSE (+ AVX if supported) in XCR0 */
    if (g_cpu_features.has_xsave) {
        uint64_t xcr0 = 0x3ULL; /* x87 + SSE */
        if (g_cpu_features.has_avx) {
            xcr0 |= 0x4ULL;     /* YMM state */
        }
        uint32_t xlo = (uint32_t)xcr0;
        uint32_t xhi = (uint32_t)(xcr0 >> 32);
        __asm__ volatile("xsetbv" : : "a"(xlo), "d"(xhi), "c"(0U));
    }

    __asm__ volatile("fninit");
}

void fpu_init_state(uint8_t *state_buf) {
    memset(state_buf, 0, FPU_CTX_MAX_SIZE);
    /* Standard initial x87 FCW = 0x037F, MXCSR = 0x1F80 in FXSAVE layout */
    uint16_t *fcw = (uint16_t *)(state_buf + 0);
    uint32_t *mxcsr = (uint32_t *)(state_buf + 24);
    *fcw = 0x037F;
    *mxcsr = 0x00001F80U;
}

void fpu_save_state(uint8_t *state_buf) {
    /* FXSAVE64 works universally across Windows 7 era & modern x86_64 CPUs */
    __asm__ volatile("fxsave64 (%0)" : : "r"(state_buf) : "memory");
}

void fpu_restore_state(const uint8_t *state_buf) {
    __asm__ volatile("fxrstor64 (%0)" : : "r"(state_buf) : "memory");
}
