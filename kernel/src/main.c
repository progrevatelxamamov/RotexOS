/*
 * RotexOS - Main Kernel Orchestrator (`kmain`)
 *
 * Boot sequence:
 *   1. Serial + Framebuffer Console (`flanterm`)
 *   2. CPUID Feature Detection (Windows 7 era SSE2 baseline + modern extensions)
 *   3. Physical Memory Manager (`PMM`), Kernel Slab Heap (`kheap`), 4-Level VMM
 *      with Shared Ring-3 Pot (`PML4[255]`, `0x00007F8000000000+`)
 *   4. Per-CPU GDT/TSS, 256-entry IDT, SYSCALL/SYSRET MSRs
 *   5. Built-in ACPI (`uACPI`) early table setup (RSDP, MADT, HPET, MCFG)
 *   6. Timekeeping (HPET / PIT-calibrated TSC + CMOS RTC) & Local/IO APIC
 *   7. 32-Priority Preemptive O(1) SMP Scheduler + Application Processor (AP) Bringup
 *   8. Full built-in `uACPI` AML Interpreter, Namespace Load & APIC `_PIC(1)` Mode
 *   9. VFS (`ramfs`, `devtmpfs`, `procfs`, `sysfs`, `ext4`) & Linux x86_64 vDSO
 *  10. Subsystems (`storage`, `video/drm-kms`, `input/evdev`, `usb`, `net`, `audio`)
 *  11. PCI/PCIe Enumeration & Ring-3 `.sys` Driver Cauldron (`*.sys` modules)
 *  12. Automatic Arch Linux Disk Mount & PID 1 (`systemd` / `startplasma-wayland` / `/sbin/init`)
 */

#include <rotex/types.h>
#include <rotex/string.h>
#include <rotex/klog.h>
#include <rotex/acpi.h>
#include <arch/x86_64/cpu.h>
#include <arch/x86_64/gdt.h>
#include <arch/x86_64/idt.h>
#include <arch/x86_64/apic.h>
#include <arch/x86_64/smp.h>
#include <mm/pmm.h>
#include <mm/heap.h>
#include <mm/vmm.h>
#include <sched/sched.h>
#include <fs/vfs.h>
#include <exec/elf.h>
#include <sys/sys_drv.h>
#include <subsys/subsys.h>
#include <abi/linux/syscall.h>
#include <limine.h>

/* Limine Boot Protocol Requests */
__attribute__((used, section(".limine_requests")))
static volatile uint64_t limine_base_revision[] = LIMINE_BASE_REVISION(6);

__attribute__((used, section(".limine_requests")))
static volatile struct limine_framebuffer_request g_fb_req = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_hhdm_request g_hhdm_req = {
    .id = LIMINE_HHDM_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_memmap_request g_memmap_req = {
    .id = LIMINE_MEMMAP_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_rsdp_request g_rsdp_req = {
    .id = LIMINE_RSDP_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_module_request g_module_req = {
    .id = LIMINE_MODULE_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t limine_requests_start_marker[] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t limine_requests_end_marker[] = LIMINE_REQUESTS_END_MARKER;

/* Post-SMP worker thread: finishes full uACPI, loads Ring-3 `.sys` drivers,
 * probes Arch Linux Ext4 rootfs, and launches PID 1 in Ring 3! */
static void kernel_late_init_thread(void *arg) {
    (void)arg;

    /* Initialize full built-in uACPI AML interpreter now that scheduler & semaphores run */
    acpi_subsystem_init_full();

    /* Enumerate PCI/PCIe buses & launch all `.sys` drivers in Shared Ring-3 Pot */
    pci_enumerate_all();
    sys_driver_manager_init();
    sys_load_boot_modules(g_module_req.response);

    /* Give Ring-3 `.sys` storage drivers (`nvme.sys`, `ahci.sys`, `virtio_blk.sys`)
     * a brief window to initialize controllers, probe partitions, and mount Arch root */
    sched_sleep_ms(120);
    storage_automount_arch_root();

    /* Candidate PID 1 entry points (Arch Linux disk -> RotexOS init fallback) */
    static const char *const init_candidates[] = {
        "/mnt/arch/usr/lib/systemd/systemd",
        "/mnt/arch/sbin/init",
        "/mnt/arch/bin/bash",
        "/sbin/rotex-init",
        "/sbin/init",
        "/bin/init",
        "/bin/sh",
        NULL
    };

    process_t *init_proc = process_create("init", NULL, false, true);
    if (!init_proc) {
        kpanic("init: Failed to create PID 1 process");
    }

    /* Open standard FDs 0 (stdin), 1 (stdout), 2 (stderr) -> `/dev/console` */
    file_desc_t *con_in = NULL, *con_out = NULL, *con_err = NULL;
    if (vfs_open_at(init_proc, AT_FDCWD, "/dev/console", O_RDWR, 0, &con_in) == 0) {
        con_out = vfs_dup_fd(con_in);
        con_err = vfs_dup_fd(con_in);
        proc_alloc_fd(init_proc, con_in,  0, 0);
        proc_alloc_fd(init_proc, con_out, 1, 0);
        proc_alloc_fd(init_proc, con_err, 2, 0);
    }

    char *init_envp[] = {
        "PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/bin:/sbin",
        "HOME=/root",
        "TERM=xterm-256color",
        "XDG_RUNTIME_DIR=/run/user/0",
        "XDG_SESSION_TYPE=wayland",
        "WAYLAND_DISPLAY=wayland-0",
        "QT_QPA_PLATFORM=wayland",
        "KWIN_COMPOSE=Q",
        NULL
    };

    for (int i = 0; init_candidates[i] != NULL; i++) {
        bool is_bash = (strstr(init_candidates[i], "bash") != NULL);
        char *init_argv[] = {
            (char *)init_candidates[i],
            is_bash ? "--rcfile" : NULL,
            is_bash ? "/etc/bash.bashrc" : NULL,
            is_bash ? "-i" : NULL,
            NULL
        };
        virt_addr_t rip = 0, rsp = 0;
        if (elf_load_executable(init_proc, init_candidates[i], init_argv, init_envp, &rip, &rsp) == 0) {
            thread_t *t = uthread_create(init_proc, "init", rip, rsp, SCHED_PRIO_COMPOSITOR);
            if (t) {
                klog(KLOG_NOTICE, "init",
                     "Launching Ring-3 PID %d ('%s') @ RIP=%p RSP=%p",
                     init_proc->pid, init_candidates[i], (void *)rip, (void *)rsp);
                sched_enqueue(t);
                return;
            }
        }
    }

    klog(KLOG_WARN, "init",
         "No userland /sbin/init binary found; Ring-3 .sys driver cauldron remains active.");
}

void kmain(void) {
    __asm__ volatile("cli");

    klog_early_init();

    if (!LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision)) {
        kpanic("Bootloader does not support Limine base revision 6");
    }

    struct limine_framebuffer *boot_fb = NULL;
    if (g_fb_req.response && g_fb_req.response->framebuffer_count > 0) {
        boot_fb = g_fb_req.response->framebuffers[0];
        klog_fb_init(boot_fb);
    }

    kprintf("\n\033[1;36m"
            "  ____       _            ___  ____  \n"
            " |  _ \\ ___ | |_ _____  _/ _ \\/ ___| \n"
            " | |_) / _ \\| __/ _ \\ \\/ / | | \\___ \\ \n"
            " |  _ < (_) | ||  __/>  <| |_| |___) |\n"
            " |_| \\_\\___/ \\__\\___/_/\\_\\\\___/|____/ \n"
            "\033[0m"
            " \033[1;37mRotexOS 64-bit UNIX Kernel\033[0m | Ring-3 .sys Cauldron | Built-in uACPI | Arch Linux ABI\n\n");

    cpu_detect_features();

    if (!g_hhdm_req.response || !g_memmap_req.response) {
        kpanic("Missing Limine HHDM or Memory Map response");
    }

    pmm_init(g_memmap_req.response, g_hhdm_req.response->offset);
    kheap_init();
    vmm_init();

    smp_init_bsp_early();
    idt_init();
    syscall_init_cpu();

    acpi_early_init(g_rsdp_req.response);
    time_init();
    lapic_init_bsp();
    madt_and_ioapic_init();

    vfs_init();
    vdso_init();

    sched_init();
    subsystems_init_all(boot_fb);
    smp_boot_all_aps();

    /* Queue high-level initialization worker thread & start 250 Hz BSP preemption timer */
    thread_t *late_worker = kthread_create("kinit_worker", kernel_late_init_thread,
                                           NULL, SCHED_PRIO_DRIVER);
    sched_enqueue(late_worker);

    lapic_timer_init(250);
    __asm__ volatile("sti");

    sched_enter_idle_loop();
}
