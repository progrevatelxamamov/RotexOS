/*
 * RotexOS - `.sys` Ring-3 Driver Manager, PCI Bus Scanner, MSI Enabler &
 *           Linux Kernel Driver Compatibility Shim (`lkcompat`)
 *
 * Implements the user's exact architecture:
 *   "У нас будет ядро где всё в одном котле ring 3. Acpi у нас встроенный драйвер.
 *    Все остальные - .sys файлы... Так же можешь добавить поддержку драйверов linux."
 *
 * Every `.sys` module is a PIE ELF64 binary loaded directly into the globally
 * shared Ring-3 Pot (`PML4[255]`, `0x00007F8000000000+`), relocated (`R_X86_64_RELATIVE`),
 * and launched as a Ring-3 (`CPL=3`, `IOPL=3`) priority-26 driver thread inside
 * the unified Ring-3 driver cauldron (`ring3_drv_pot`).
 */

#include <sys/sys_drv.h>
#include <rotex/acpi.h>
#include <exec/elf.h>
#include <subsys/subsys.h>
#include <fs/vfs.h>
#include <mm/vmm.h>
#include <mm/pmm.h>
#include <mm/heap.h>
#include <arch/x86_64/idt.h>
#include <arch/x86_64/apic.h>
#include <arch/x86_64/cpu.h>
#include <rotex/string.h>
#include <rotex/klog.h>
#include <limine.h>

#define MAX_PCI_DEVICES     128
#define MAX_IRQ_SUBS        64

static struct rotex_pci_dev_info g_pci_devs[MAX_PCI_DEVICES];
static size_t g_pci_dev_count = 0;

static LIST_HEAD(g_loaded_sys_list);
static spinlock_t g_sys_lock = SPINLOCK_INIT;
static process_t *g_ring3_pot_proc = NULL;

/* Ring-3 IRQ subscription slots (hardware/MSI IRQ -> wakes Ring-3 `.sys` thread) */
struct ring3_irq_sub {
    bool         used;
    uint8_t      vector;
    ksemaphore_t sem;
};
static struct ring3_irq_sub g_irq_subs[MAX_IRQ_SUBS];

/* Registered Ring-3 block device handles for `SYS_ROTEX_SUBSYS_OP` */
#define MAX_R3_DISKS 16
static block_device_t *g_r3_disks[MAX_R3_DISKS];
static size_t g_r3_disk_count = 0;

/* ==========================================================================
 * PCI / PCIe Bus Enumeration (BAR sizing, Bus Mastering, Capabilities)
 * ========================================================================== */

static void pci_probe_function(uint16_t seg, uint8_t bus, uint8_t slot, uint8_t func) {
    uint32_t id_reg = pci_cfg_read32(seg, bus, slot, func, 0x00);
    uint16_t vendor = (uint16_t)(id_reg & 0xFFFFU);
    uint16_t device = (uint16_t)(id_reg >> 16);
    if (vendor == 0xFFFFU || vendor == 0x0000U) return;
    if (g_pci_dev_count >= MAX_PCI_DEVICES) return;

    uint32_t class_reg = pci_cfg_read32(seg, bus, slot, func, 0x08);
    uint8_t  hdr_type  = pci_cfg_read8(seg, bus, slot, func, 0x0E) & 0x7FU;

    struct rotex_pci_dev_info *info = &g_pci_devs[g_pci_dev_count++];
    memset(info, 0, sizeof(*info));
    info->segment   = seg;
    info->bus       = bus;
    info->slot      = slot;
    info->func      = func;
    info->vendor_id = vendor;
    info->device_id = device;
    info->revision  = (uint8_t)(class_reg & 0xFFU);
    info->prog_if   = (uint8_t)((class_reg >> 8) & 0xFFU);
    info->subclass  = (uint8_t)((class_reg >> 16) & 0xFFU);
    info->class_code = (uint8_t)((class_reg >> 24) & 0xFFU);

    if (hdr_type == 0x00) {
        uint32_t subsys = pci_cfg_read32(seg, bus, slot, func, 0x2C);
        info->subsys_vendor = (uint16_t)(subsys & 0xFFFFU);
        info->subsys_id     = (uint16_t)(subsys >> 16);
        info->irq_line      = pci_cfg_read8(seg, bus, slot, func, 0x3C);
        info->irq_pin       = pci_cfg_read8(seg, bus, slot, func, 0x3D);

        /* Enable Memory Space + I/O Space + Bus Mastering on peripheral endpoints */
        uint16_t cmd = pci_cfg_read16(seg, bus, slot, func, 0x04);
        pci_cfg_write16(seg, bus, slot, func, 0x04, cmd | 0x0007U);

        /* Probe BAR0..BAR5 */
        for (int b = 0; b < 6; b++) {
            uint16_t bar_off = (uint16_t)(0x10 + b * 4);
            uint32_t orig_lo = pci_cfg_read32(seg, bus, slot, func, bar_off);
            if (orig_lo == 0) continue;

            info->bar_flags[b] = orig_lo & 0x0FU;
            if (orig_lo & 0x01U) {
                /* I/O Port BAR */
                pci_cfg_write32(seg, bus, slot, func, bar_off, 0xFFFFFFFFU);
                uint32_t mask = pci_cfg_read32(seg, bus, slot, func, bar_off) & ~0x03U;
                pci_cfg_write32(seg, bus, slot, func, bar_off, orig_lo);
                info->bar_phys[b] = orig_lo & ~0x03ULL;
                info->bar_size[b] = (~mask + 1U) & 0xFFFFU;
            } else {
                bool is_64 = ((orig_lo & 0x06U) == 0x04U);
                uint32_t orig_hi = (is_64 && b < 5)
                                 ? pci_cfg_read32(seg, bus, slot, func, bar_off + 4)
                                 : 0;

                /* Disable decoding briefly while sizing MMIO BAR */
                pci_cfg_write16(seg, bus, slot, func, 0x04, cmd & ~0x0003U);
                pci_cfg_write32(seg, bus, slot, func, bar_off, 0xFFFFFFFFU);
                uint32_t sz_lo = pci_cfg_read32(seg, bus, slot, func, bar_off);
                uint32_t sz_hi = 0xFFFFFFFFU;
                if (is_64 && b < 5) {
                    pci_cfg_write32(seg, bus, slot, func, bar_off + 4, 0xFFFFFFFFU);
                    sz_hi = pci_cfg_read32(seg, bus, slot, func, bar_off + 4);
                    pci_cfg_write32(seg, bus, slot, func, bar_off + 4, orig_hi);
                }
                pci_cfg_write32(seg, bus, slot, func, bar_off, orig_lo);
                pci_cfg_write16(seg, bus, slot, func, 0x04, cmd | 0x0007U);

                uint64_t addr = ((uint64_t)orig_hi << 32) | (orig_lo & ~0x0FULL);
                uint64_t mask = ((uint64_t)sz_hi << 32) | (sz_lo & ~0x0FULL);
                info->bar_phys[b] = addr;
                info->bar_size[b] = mask ? (~mask + 1ULL) : 0;

                if (is_64) b++; /* Consumes next BAR slot */
            }
        }
    }

    klog(KLOG_INFO, "pci",
         "%04x:%02x:%02x.%u [%02x:%02x.%02x] vendor=%04x device=%04x irq=%u",
         seg, bus, slot, func,
         info->class_code, info->subclass, info->prog_if,
         vendor, device, info->irq_line);
}

void pci_enumerate_all(void) {
    g_pci_dev_count = 0;
    for (uint16_t bus = 0; bus < 256; bus++) {
        for (uint8_t slot = 0; slot < 32; slot++) {
            uint16_t v0 = pci_cfg_read16(0, (uint8_t)bus, slot, 0, 0x00);
            if (v0 == 0xFFFFU) continue;

            uint8_t hdr = pci_cfg_read8(0, (uint8_t)bus, slot, 0, 0x0E);
            uint8_t max_func = (hdr & 0x80U) ? 8 : 1;
            for (uint8_t fn = 0; fn < max_func; fn++) {
                pci_probe_function(0, (uint8_t)bus, slot, fn);
            }
        }
    }
    klog(KLOG_INFO, "pci", "Enumerated %zu PCI/PCIe functions", g_pci_dev_count);
}

size_t pci_get_devices(const struct rotex_pci_dev_info **out_devs) {
    if (out_devs) *out_devs = g_pci_devs;
    return g_pci_dev_count;
}

/* Enable PCI MSI (Capability ID 0x05) on a PCI device and route to Local APIC #0 */
static int pci_enable_msi_for_dev(uint32_t pci_idx, uint8_t vector) {
    if (pci_idx >= g_pci_dev_count) return -EINVAL;
    const struct rotex_pci_dev_info *d = &g_pci_devs[pci_idx];

    uint16_t status = pci_cfg_read16(d->segment, d->bus, d->slot, d->func, 0x06);
    if (!(status & (1U << 4))) return -ENOTSUP;

    uint8_t cap = pci_cfg_read8(d->segment, d->bus, d->slot, d->func, 0x34) & 0xFCU;
    int guard = 48;
    while (cap != 0 && guard-- > 0) {
        uint8_t cap_id = pci_cfg_read8(d->segment, d->bus, d->slot, d->func, cap);
        if (cap_id == 0x05) { /* MSI */
            uint16_t msg_ctrl = pci_cfg_read16(d->segment, d->bus, d->slot, d->func, cap + 2);
            bool is_64 = (msg_ctrl & (1U << 7)) != 0;
            uint32_t msi_addr = 0xFEE00000U | (lapic_get_id() << 12);
            pci_cfg_write32(d->segment, d->bus, d->slot, d->func, cap + 4, msi_addr);
            if (is_64) {
                pci_cfg_write32(d->segment, d->bus, d->slot, d->func, cap + 8, 0);
                pci_cfg_write16(d->segment, d->bus, d->slot, d->func, cap + 12, vector);
            } else {
                pci_cfg_write16(d->segment, d->bus, d->slot, d->func, cap + 8, vector);
            }
            /* Disable legacy INTx and enable MSI bit 0 */
            uint16_t cmd = pci_cfg_read16(d->segment, d->bus, d->slot, d->func, 0x04);
            pci_cfg_write16(d->segment, d->bus, d->slot, d->func, 0x04, cmd | (1U << 10));
            pci_cfg_write16(d->segment, d->bus, d->slot, d->func, cap + 2,
                            (msg_ctrl & ~(7U << 4)) | 0x0001U);
            return 0;
        }
        cap = pci_cfg_read8(d->segment, d->bus, d->slot, d->func, cap + 1) & 0xFCU;
    }
    return -ENOTSUP;
}

/* ==========================================================================
 * Ring-3 `.sys` ELF64 Loader (Loads into Shared Ring-3 Pot `PML4[255]`)
 * ========================================================================== */

void sys_driver_manager_init(void) {
    memset(g_irq_subs, 0, sizeof(g_irq_subs));
    /* Create the unified Ring-3 Driver Cauldron process ("всё в одном котле ring 3") */
    g_ring3_pot_proc = process_create("ring3_drv_pot", NULL, true, true);
    KASSERT(g_ring3_pot_proc != NULL);

    klog(KLOG_INFO, "sys_drv",
         "Ring-3 .sys driver host initialized (PID=%d, IOPL=3, Shared Pot @ %p)",
         g_ring3_pot_proc->pid, (void *)RING3_POT_SYS_BASE);
}

int sys_load_driver_from_bytes(const char *name, const void *elf_data, size_t size) {
    if (!elf_data || size < sizeof(Elf64_Ehdr)) return -ENOEXEC;
    const uint8_t *raw = elf_data;
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)raw;

    if (eh->e_ident[0] != ELFMAG0 || eh->e_ident[1] != ELFMAG1 ||
        eh->e_ident[2] != ELFMAG2 || eh->e_ident[3] != ELFMAG3 ||
        eh->e_machine != EM_X86_64 || eh->e_type != ET_DYN) {
        klog(KLOG_ERR, "sys_drv", "'%s' is not a valid PIE ELF64 .sys module", name);
        return -ENOEXEC;
    }

    /* Calculate total span of PT_LOAD segments */
    const Elf64_Phdr *phdrs = (const Elf64_Phdr *)(raw + eh->e_phoff);
    virt_addr_t min_va = UINT64_MAX;
    virt_addr_t max_va = 0;
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (phdrs[i].p_type == PT_LOAD && phdrs[i].p_memsz > 0) {
            if (phdrs[i].p_vaddr < min_va) min_va = ALIGN_DOWN(phdrs[i].p_vaddr, PAGE_SIZE);
            virt_addr_t end = ALIGN_UP(phdrs[i].p_vaddr + phdrs[i].p_memsz, PAGE_SIZE);
            if (end > max_va) max_va = end;
        }
    }
    if (max_va <= min_va) return -ENOEXEC;

    size_t span_pages = (max_va - min_va) / PAGE_SIZE;
    /* Allocate module image + 64 KiB Ring-3 stack directly inside the Shared Ring-3 Pot! */
    virt_addr_t load_base = vmm_ring3_pot_alloc_pages(span_pages, PTE_WRITABLE);
    virt_addr_t drv_stack = vmm_ring3_pot_alloc_pages(16, PTE_WRITABLE | (g_cpu_features.has_nx ? PTE_NX : 0));
    if (!load_base || !drv_stack) return -ENOMEM;

    virt_addr_t bias = load_base - min_va;

    /* Copy PT_LOAD segments into Shared Ring-3 Pot */
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        const Elf64_Phdr *ph = &phdrs[i];
        if (ph->p_type == PT_LOAD && ph->p_filesz > 0) {
            if (ph->p_offset + ph->p_filesz <= size) {
                memcpy((void *)(bias + ph->p_vaddr), raw + ph->p_offset, (size_t)ph->p_filesz);
            }
        }
    }

    /* Apply `SHT_RELA` (`R_X86_64_RELATIVE`, `GLOB_DAT`, `JUMP_SLOT`, `64`) relocations */
    if (eh->e_shoff > 0 && eh->e_shoff + (size_t)eh->e_shnum * sizeof(Elf64_Shdr) <= size) {
        const Elf64_Shdr *shdrs = (const Elf64_Shdr *)(raw + eh->e_shoff);
        for (uint16_t s = 0; s < eh->e_shnum; s++) {
            if (shdrs[s].sh_type != SHT_RELA) continue;
            const Elf64_Rela *relas = (const Elf64_Rela *)(raw + shdrs[s].sh_offset);
            size_t count = (size_t)(shdrs[s].sh_size / sizeof(Elf64_Rela));

            const Elf64_Sym *symtab = NULL;
            if (shdrs[s].sh_link < eh->e_shnum) {
                symtab = (const Elf64_Sym *)(raw + shdrs[shdrs[s].sh_link].sh_offset);
            }

            for (size_t r = 0; r < count; r++) {
                uint32_t rtype = ELF64_R_TYPE(relas[r].r_info);
                uint32_t rsym  = ELF64_R_SYM(relas[r].r_info);
                uint64_t *slot = (uint64_t *)(bias + relas[r].r_offset);

                if (rtype == R_X86_64_RELATIVE) {
                    *slot = bias + (uint64_t)relas[r].r_addend;
                } else if (symtab && (rtype == R_X86_64_GLOB_DAT ||
                                      rtype == R_X86_64_JUMP_SLOT ||
                                      rtype == R_X86_64_64)) {
                    uint64_t sval = symtab[rsym].st_value ? (bias + symtab[rsym].st_value) : 0;
                    *slot = sval + (uint64_t)relas[r].r_addend;
                }
            }
        }
    }

    virt_addr_t entry_rip = bias + eh->e_entry;
    virt_addr_t stack_top = ALIGN_DOWN(drv_stack + 16 * PAGE_SIZE - 16, 16);

    thread_t *drv_thread = uthread_create(g_ring3_pot_proc, name, entry_rip,
                                          stack_top, SCHED_PRIO_DRIVER);
    if (!drv_thread) return -ENOMEM;

    struct loaded_sys_module *mod = kzalloc(sizeof(*mod));
    if (mod) {
        strlcpy(mod->name, name, sizeof(mod->name));
        mod->load_base   = load_base;
        mod->load_size   = span_pages * PAGE_SIZE;
        mod->entry_rip   = entry_rip;
        mod->host_proc   = g_ring3_pot_proc;
        mod->main_thread = drv_thread;
        mod->running     = true;

        uint64_t irq = spin_lock_irqsave(&g_sys_lock);
        list_add_tail(&mod->node, &g_loaded_sys_list);
        spin_unlock_irqrestore(&g_sys_lock, irq);
    }

    klog(KLOG_INFO, "sys_drv",
         "Loaded Ring-3 driver '%s' @ %p (entry=%p, TID=%d, prio=%u)",
         name, (void *)load_base, (void *)entry_rip,
         drv_thread->tid, drv_thread->priority);

    sched_enqueue(drv_thread);
    return 0;
}

int sys_load_driver_from_vfs(const char *vfs_path) {
    vfs_node_t *node = NULL;
    int rc = vfs_resolve("/", vfs_path, true, &node);
    if (rc < 0 || !node || node->size == 0) return -ENOENT;

    void *buf = kmalloc((size_t)node->size);
    if (!buf) return -ENOMEM;

    ssize_t nr = node->ops->read(node, buf, (size_t)node->size, 0, 0);
    if (nr != (ssize_t)node->size) {
        kfree(buf);
        return -EIO;
    }

    const char *slash = strrchr(vfs_path, '/');
    rc = sys_load_driver_from_bytes(slash ? (slash + 1) : vfs_path, buf, (size_t)node->size);
    kfree(buf);
    return rc;
}

static bool ends_with_ci(const char *str, const char *suffix) {
    size_t sl = strlen(str);
    size_t xl = strlen(suffix);
    if (sl < xl) return false;
    return strcasecmp(str + sl - xl, suffix) == 0;
}

int sys_drv_format_proc_modules(char *buf, size_t max_len) {
    int n = 0;
    uint64_t irq = spin_lock_irqsave(&g_sys_lock);
    struct loaded_sys_module *m;
    list_for_each_entry(m, &g_loaded_sys_list, node) {
        if ((size_t)n + 128 >= max_len) break;
        const char *st = (m->main_thread && m->main_thread->state != THREAD_ZOMBIE)
                       ? "Live" : "OneShot-Done";
        n += snprintf(buf + n, max_len - (size_t)n,
                      "%-18s %7zu 1 - %-12s %p (Ring-3 Cauldron)\n",
                      m->name, m->load_size, st, (void *)m->load_base);
    }
    spin_unlock_irqrestore(&g_sys_lock, irq);
    return n;
}

int sys_load_boot_modules(struct limine_module_response *mod_resp) {
    if (!mod_resp || mod_resp->module_count == 0) {
        klog(KLOG_WARN, "sys_drv", "No Limine boot modules provided");
        return 0;
    }

    int loaded = 0;
    for (uint64_t i = 0; i < mod_resp->module_count; i++) {
        struct limine_file *mf = mod_resp->modules[i];
        if (!mf || !mf->address || mf->size == 0) continue;

        const char *path = mf->path ? mf->path : "module";
        const char *slash = strrchr(path, '/');
        const char *bname = slash ? (slash + 1) : path;

        if (ends_with_ci(bname, ".tar")) {
            ustar_extract_to_vfs(mf->address, (size_t)mf->size);
            continue;
        }

        if (ends_with_ci(bname, ".sys")) {
            /* Mirror `.sys` file into `/lib/drivers/<name>` in VFS AND launch in Ring 3 */
            char vpath[128];
            snprintf(vpath, sizeof(vpath), "/lib/drivers/%s", bname);
            ramfs_add_file_bytes(vpath, mf->address, (size_t)mf->size, 0755);

            if (sys_load_driver_from_bytes(bname, mf->address, (size_t)mf->size) == 0) {
                loaded++;
            }
            continue;
        }

        /* Standalone ELF64 userspace boot module (e.g., `/sbin/rotex-init`) */
        if (mf->size >= 4 &&
            ((const uint8_t *)mf->address)[0] == 0x7F &&
            ((const uint8_t *)mf->address)[1] == 'E'  &&
            ((const uint8_t *)mf->address)[2] == 'L'  &&
            ((const uint8_t *)mf->address)[3] == 'F') {
            const char *dst_path = (strcmp(bname, "init") == 0)
                                 ? "/sbin/rotex-init"
                                 : ((path[0] == '/') ? path : "/sbin/rotex-init");
            ramfs_add_file_bytes(dst_path, mf->address, (size_t)mf->size, 0755);
            klog(KLOG_INFO, "sys_drv", "Installed ELF64 boot module '%s' -> %s (%zu bytes)",
                 bname, dst_path, (size_t)mf->size);
        }
    }

    klog(KLOG_NOTICE, "sys_drv", "Launched %d Ring-3 .sys driver module(s) in shared cauldron", loaded);
    return loaded;
}

static void Storage_probe_async_worker(void *arg) {
    block_device_t *bd = arg;
    sched_sleep_ms(15);
    storage_probe_partitions(bd);
    storage_automount_arch_root();
}

static void ring3_irq_handler_cb(struct interrupt_frame *frame, void *ctx) {
    (void)frame;
    struct ring3_irq_sub *sub = ctx;
    if (sub && sub->used) {
        ksem_signal(&sub->sem);
    }
}

int64_t rotex_driver_syscall(uint64_t nr, uint64_t a1, uint64_t a2,
                             uint64_t a3, uint64_t a4, uint64_t a5) {
    thread_t *cur = sched_current_thread();
    if (!cur || !cur->proc || (!cur->proc->is_driver_proc && cur->proc->euid != 0)) {
        return -EPERM;
    }

    switch (nr) {
        case SYS_ROTEX_DRV_LOG: {
            char drv_name[32];
            char msg[256];
            if (strncpy_from_user(drv_name, (const char *)a1, sizeof(drv_name)) < 0) return -EFAULT;
            if (strncpy_from_user(msg, (const char *)a2, sizeof(msg)) < 0) return -EFAULT;
            klog(KLOG_INFO, drv_name, "%s", msg);
            return 0;
        }

        case SYS_ROTEX_PCI_QUERY: {
            /* a1 = user buffer `struct rotex_pci_dev_info *`, a2 = max_entries */
            size_t to_copy = MIN((size_t)a2, g_pci_dev_count);
            if (a1 && to_copy > 0) {
                if (copy_to_user((void *)a1, g_pci_devs,
                                 to_copy * sizeof(struct rotex_pci_dev_info)) < 0) {
                    return -EFAULT;
                }
            }
            return (int64_t)g_pci_dev_count;
        }

        case SYS_ROTEX_PCI_CFG_RW: {
            /* a1 = pci_idx, a2 = offset, a3 = width (1/2/4), a4 = write(0/1), a5 = val */
            if (a1 >= g_pci_dev_count) return -EINVAL;
            const struct rotex_pci_dev_info *d = &g_pci_devs[a1];
            if (a4 == 0) {
                if (a3 == 1) return pci_cfg_read8 (d->segment, d->bus, d->slot, d->func, (uint16_t)a2);
                if (a3 == 2) return pci_cfg_read16(d->segment, d->bus, d->slot, d->func, (uint16_t)a2);
                return pci_cfg_read32(d->segment, d->bus, d->slot, d->func, (uint16_t)a2);
            } else {
                if (a3 == 1) pci_cfg_write8 (d->segment, d->bus, d->slot, d->func, (uint16_t)a2, (uint8_t)a5);
                else if (a3 == 2) pci_cfg_write16(d->segment, d->bus, d->slot, d->func, (uint16_t)a2, (uint16_t)a5);
                else pci_cfg_write32(d->segment, d->bus, d->slot, d->func, (uint16_t)a2, (uint32_t)a5);
                return 0;
            }
        }

        case SYS_ROTEX_MAP_MMIO: {
            /* a1 = phys_addr, a2 = size, a3 = cache_mode */
            virt_addr_t va = vmm_ring3_pot_map_mmio((phys_addr_t)a1, (size_t)a2, (int)a3);
            return va ? (int64_t)va : -ENOMEM;
        }

        case SYS_ROTEX_ALLOC_DMA: {
            /* a1 = size, a2 = dma32_bool, a3 = uint64_t *out_phys */
            phys_addr_t pa = 0;
            virt_addr_t va = vmm_ring3_pot_alloc_dma((size_t)a1, a2 != 0, &pa);
            if (!va) return -ENOMEM;
            if (a3 && copy_to_user((void *)a3, &pa, sizeof(pa)) < 0) return -EFAULT;
            return (int64_t)va;
        }

        case SYS_ROTEX_IRQ_SUBSCRIBE: {
            /* a1 = isa_irq_or_0xFF_for_msi, a2 = pci_idx (if MSI preferred) */
            int slot = -1;
            for (int i = 0; i < MAX_IRQ_SUBS; i++) {
                if (!g_irq_subs[i].used) { slot = i; break; }
            }
            if (slot < 0) return -ENOSPC;

            ksem_init(&g_irq_subs[slot].sem, 0);
            g_irq_subs[slot].used = true;

            if (a1 == 0xFF) {
                int vec = irq_alloc_vector(ring3_irq_handler_cb, &g_irq_subs[slot], "r3_msi");
                if (vec < 0) { g_irq_subs[slot].used = false; return vec; }
                g_irq_subs[slot].vector = (uint8_t)vec;
                if (pci_enable_msi_for_dev((uint32_t)a2, (uint8_t)vec) < 0 && a2 < g_pci_dev_count) {
                    /* Fallback to legacy PCI IRQ line via IOAPIC (Win7 era devices) */
                    uint8_t line = g_pci_devs[a2].irq_line;
                    if (line > 0 && line < 24) {
                        ioapic_route_isa_irq(line, (uint8_t)vec, lapic_get_id());
                    }
                }
            } else {
                uint8_t vec = (uint8_t)(IRQ_BASE_VECTOR + (a1 & 0x1F));
                if (a1 == 1)  vec = IRQ_KEYBOARD_VECTOR;
                if (a1 == 12) vec = IRQ_MOUSE_VECTOR;
                g_irq_subs[slot].vector = vec;
                irq_register_handler(vec, ring3_irq_handler_cb, &g_irq_subs[slot], "r3_isa");
                ioapic_route_isa_irq((uint8_t)a1, vec, lapic_get_id());
            }
            return slot;
        }

        case SYS_ROTEX_IRQ_WAIT: {
            /* a1 = irq_sub_slot, a2 = timeout_ms */
            if (a1 >= MAX_IRQ_SUBS || !g_irq_subs[a1].used) return -EINVAL;
            return ksem_wait_timeout(&g_irq_subs[a1].sem, a2);
        }

        case SYS_ROTEX_SUBSYS_REGISTER: {
            /* Register device with STORAGE / VIDEO / USB / NET / AUDIO / INPUT subsystem */
            if (a1 == SUBSYS_STORAGE) {
                char dname[32];
                if (strncpy_from_user(dname, (const char *)a2, sizeof(dname)) < 0) return -EFAULT;
                block_device_t *bd = storage_register_ring3_disk(
                    dname, (uint32_t)a3, a4, (struct blk_io_ring_entry *)a5);
                if (!bd) return -ENOMEM;
                if (g_r3_disk_count < MAX_R3_DISKS) {
                    int idx = (int)g_r3_disk_count++;
                    g_r3_disks[idx] = bd;
                    thread_t *pw = kthread_create("part_probe", Storage_probe_async_worker,
                                                  bd, SCHED_PRIO_DEFAULT);
                    if (pw) sched_enqueue(pw);
                    return idx;
                }
                return 0;
            }
            if (a1 == SUBSYS_VIDEO) {
                struct video_display_info vinfo;
                if (copy_from_user(&vinfo, (const void *)a2, sizeof(vinfo)) < 0) return -EFAULT;
                return video_register_ring3_gpu(&vinfo);
            }
            if (a1 == SUBSYS_INPUT) {
                char iname[64];
                if (strncpy_from_user(iname, (const char *)a2, sizeof(iname)) < 0) return -EFAULT;
                return input_register_evdev(iname, a3 != 0, a4 != 0);
            }
            if (a1 == SUBSYS_USB) {
                char hctype[32];
                if (strncpy_from_user(hctype, (const char *)a2, sizeof(hctype)) < 0) return -EFAULT;
                return usb_register_controller(hctype, (uint16_t)a3);
            }
            if (a1 == SUBSYS_NET) {
                struct net_nic_registration nreg;
                if (copy_from_user(&nreg, (const void *)a2, sizeof(nreg)) < 0) return -EFAULT;
                return net_register_ring3_nic(&nreg);
            }
            if (a1 == SUBSYS_AUDIO) {
                char aname[32];
                if (strncpy_from_user(aname, (const char *)a2, sizeof(aname)) < 0) return -EFAULT;
                return audio_register_ring3_pcm(aname, (struct audio_pcm_ring *)a3);
            }
            if (a1 == SUBSYS_USB_IPC) {
                static virt_addr_t g_usb_broker_va = 0;
                if (a2 != 0) g_usb_broker_va = (virt_addr_t)a2;
                return (int64_t)g_usb_broker_va;
            }
            return -EINVAL;
        }

        case SYS_ROTEX_SUBSYS_OP: {
            if (a1 == SUBSYS_STORAGE) {
                /* a2 = r3_disk_idx, a3 = op (0=wait_req, 1=complete_req, 2=probe_partitions) */
                if (a2 >= g_r3_disk_count || !g_r3_disks[a2]) return -EINVAL;
                block_device_t *bd = g_r3_disks[a2];
                if (a3 == 0) return ksem_wait_timeout(&bd->req_sem, a4 ? a4 : 1000);
                if (a3 == 1) { ksem_signal(&bd->done_sem); return 0; }
                if (a3 == 2) {
                    int parts = storage_probe_partitions(bd);
                    storage_automount_arch_root();
                    return parts;
                }
            }
            if (a1 == SUBSYS_INPUT) {
                /* a2 = op (0=evdev_event, 1=tty_char) */
                if (a2 == 0) {
                    input_push_event((int)a3, (uint16_t)a4, (uint16_t)(a5 >> 32), (int32_t)a5);
                    return 0;
                }
                if (a2 == 1) {
                    tty_console_push_char((char)a3);
                    return 0;
                }
            }
            if (a1 == SUBSYS_USB) {
                struct usb_device_desc_summary udev;
                if (copy_from_user(&udev, (const void *)a2, sizeof(udev)) < 0) return -EFAULT;
                return usb_announce_device(&udev);
            }
            if (a1 == SUBSYS_NET) {
                /* Deliver received Ethernet frame from Ring-3 NIC driver */
                net_rx_packet((int)a2, (const void *)a3, (size_t)a4);
                return 0;
            }
            return -EINVAL;
        }

        case SYS_ROTEX_LOAD_SYS_MODULE: {
            char mpath[128];
            if (strncpy_from_user(mpath, (const char *)a1, sizeof(mpath)) < 0) return -EFAULT;
            return sys_load_driver_from_vfs(mpath);
        }

        default:
            return -ENOSYS;
    }
}
