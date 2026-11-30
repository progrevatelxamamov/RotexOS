/*
 * RotexOS - x86_64 Assembly Routines:
 *   1. 256 IDT Interrupt/Exception Stubs + `isr_stub_table`
 *   2. `swapgs`-aware Common Interrupt Entry & `iretq_restore_frame`
 *   3. Fast AMD64 `syscall_entry_asm` (`MSR_LSTAR`)
 *   4. Thread `context_switch(uint64_t *old_rsp, uint64_t new_rsp)`
 */

.section .text

.global isr_common_entry
.global syscall_entry_asm
.global context_switch
.global isr_stub_table
.extern idt_dispatch_interrupt
.extern linux_syscall_dispatch

/* ==========================================================================
 * Common ISR Entry & Exit (`struct interrupt_frame`)
 * ========================================================================== */
isr_common_entry:
    /* Check CS RPL in frame (at rsp + 16: vector=0, err=8, rip=16, cs=24) */
    testb $3, 24(%rsp)
    jz 1f
    swapgs
1:
    cld
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15

    movq %rsp, %rdi
    /* Align stack to 16 bytes for System V C ABI call */
    movq %rsp, %rbp
    andq $-16, %rsp
    call idt_dispatch_interrupt
    movq %rbp, %rsp

.Liretq_pop_frame:
    /* When falling through from above, %rsp already points to frame */
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax

    /* Skip vector + error_code (16 bytes) */
    addq $16, %rsp

    /* Check if returning to Ring 3 (CS & 3 != 0) */
    testb $3, 8(%rsp)
    jz 2f
    swapgs
2:
    iretq

/* Helper entry when C code calls `iretq_restore_frame(struct interrupt_frame *f)` */
.global iretq_jump_to_frame
iretq_jump_to_frame:
    cli
    movq %rdi, %rsp
    jmp .Liretq_pop_frame

/* ==========================================================================
 * Fast AMD64 `SYSCALL` Entry (`LSTAR`)
 * On entry:
 *   RCX = user RIP, R11 = user RFLAGS, RAX = syscall_nr
 *   Args in RDI, RSI, RDX, R10, R8, R9
 *   Interrupts are masked via `MSR_SFMASK` (`RFLAGS_IF | RFLAGS_DF`).
 * ========================================================================== */
syscall_entry_asm:
    swapgs
    /* Save Ring-3 RSP into per_cpu_data->user_rsp_tmp (offset 16) */
    movq %rsp, %gs:16
    /* Load Ring-0 kernel stack from per_cpu_data->kernel_rsp (offset 8) */
    movq %gs:8, %rsp

    /* Synthesize an exact `struct interrupt_frame` on the kernel stack!
     * This lets `fork()`, `clone()`, `execve()`, and `rt_sigreturn()` inspect
     * or mutate any register seamlessly, and exit via SYSRET or IRETQ! */
    pushq $0x23             /* ss     = USER_DS */
    pushq %gs:16            /* rsp    = saved Ring-3 RSP */
    pushq %r11              /* rflags = saved R11 */
    pushq $0x2B             /* cs     = USER_CS */
    pushq %rcx              /* rip    = saved RCX */
    pushq $0                /* error_code */
    pushq $0x80             /* vector = syscall marker */

    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15

    sti

    movq %rsp, %rdi
    movq %rsp, %rbp
    andq $-16, %rsp
    call linux_syscall_dispatch
    movq %rbp, %rsp

    cli
    /* Store return value into frame->rax (offset 14*8 = 112) */
    movq %rax, 112(%rsp)

    /* Deliver any unmasked pending Ring-3 signals (or preserve rt_sigreturn frame) */
    movq %rsp, %rdi
    movq %rsp, %rbp
    andq $-16, %rsp
    call linux_deliver_pending_signals
    movq %rbp, %rsp

    /* Use `iretq` path so even non-canonical corner cases, modified RCX/R11
     * (`execve`, `clone`, signals, `rt_sigreturn`), or IOPL=3 flags are restored 100% faithfully! */
    jmp .Liretq_pop_frame

/* ==========================================================================
 * Cooperative / Preemptive Kernel Stack Context Switch
 * void context_switch(uint64_t *old_rsp, uint64_t new_rsp)
 * ========================================================================== */
context_switch:
    pushq %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15

    movq %rsp, (%rdi)
    movq %rsi, %rsp

    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    retq

/* ==========================================================================
 * Generate all 256 IDT Vector Stubs
 * ========================================================================== */
.macro ISR_NOERR vec
isr_stub_\vec:
    pushq $0
    pushq $\vec
    jmp isr_common_entry
.endm

.macro ISR_ERR vec
isr_stub_\vec:
    pushq $\vec
    jmp isr_common_entry
.endm

ISR_NOERR 0
ISR_NOERR 1
ISR_NOERR 2
ISR_NOERR 3
ISR_NOERR 4
ISR_NOERR 5
ISR_NOERR 6
ISR_NOERR 7
ISR_ERR   8
ISR_NOERR 9
ISR_ERR   10
ISR_ERR   11
ISR_ERR   12
ISR_ERR   13
ISR_ERR   14
ISR_NOERR 15
ISR_NOERR 16
ISR_ERR   17
ISR_NOERR 18
ISR_NOERR 19
ISR_NOERR 20
ISR_ERR   21
ISR_NOERR 22
ISR_NOERR 23
ISR_NOERR 24
ISR_NOERR 25
ISR_NOERR 26
ISR_NOERR 27
ISR_NOERR 28
ISR_ERR   29
ISR_ERR   30
ISR_NOERR 31

.altmacro
.macro GEN_ISR vec
    ISR_NOERR \vec
.endm

.set v, 32
.rept 224
    GEN_ISR %v
    .set v, v + 1
.endr

.section .rodata
.align 8
isr_stub_table:
.macro EMIT_PTR vec
    .quad isr_stub_\vec
.endm
.set v, 0
.rept 256
    EMIT_PTR %v
    .set v, v + 1
.endr
